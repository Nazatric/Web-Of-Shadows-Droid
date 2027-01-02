// gpu/device.cpp
// Copyright Rien Gupta <rgupta9@scu.edu>
// BSD 3-Clause

#include "gpu/device.h"
#include "gpu/bind_memo_logic.h"
#include "gpu/frame_gen.h"
#include "gpu/gpu_timing.h"
#include "gpu/memory_report.h"
#include "gpu/pipeline/pipeline_cache.h"
#include "gpu/pipeline/pso_precache.h"

#include <cmath>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>
#include <format>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

#include <rex/filesystem.h>
#include <rex/runtime.h>
#include <rex/settings_registry.h>

#if !defined(__PROSPERO__) && !defined(__ANDROID__)
#include <SDL3/SDL.h>
#endif
#include <plume_render_interface.h>
#include <rex/cvar.h>
#include <plume_render_interface_builders.h>
#if defined(EOT_D3D12)
#include <plume_d3d12.h>
#else
#include <plume_vulkan.h>
#endif

#if !defined(_WIN32)
#include <dlfcn.h>
#include <sched.h>
#endif
#if defined(__APPLE__)
#include <mach/mach_time.h>
#include <mach/thread_act.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <sys/sysctl.h>
#endif
#if !defined(_WIN32)

#include <fstream>
#endif
#if defined(__PROSPERO__)
// WoS port (fix46): thread pinning on the console (see PinThreadToPhysicalCore)
#include <pthread.h>
#include <pthread_np.h>
#include <sys/cpuset.h>
extern "C" int wos_cpu_layout_render_cpu();  // wos/app/wos_ps5_threads.cpp
extern "C" int ps5_pthread_setaffinity_np(pthread_t thread, size_t size, const void *set);
#endif
#include <rex/ui/window.h>

#include <renderdoc_app.h>

#include "core/logging.h"
#include "gpu/backend.h"
#include "gpu/render_thread.h"
#include "gpu/format.h"
#include "gpu/settings.h"
#include "gpu/shaders/guest_shaders.h"
#include "platform/display.h"
#if defined(__APPLE__)
#include "platform/moltenvk.h"
#endif

#if defined(EOT_D3D12)
#include "shaders/blit_ps.hlsl.dxil.h"
#include "shaders/copy_depth_ps.hlsl.dxil.h"
#include "shaders/copy_vs.hlsl.dxil.h"
#include "shaders/resolve_msaa_color_2x_ps.hlsl.dxil.h"
#include "shaders/resolve_msaa_color_4x_ps.hlsl.dxil.h"
#include "shaders/resolve_msaa_color_8x_ps.hlsl.dxil.h"
#include "shaders/resolve_msaa_depth_2x_ps.hlsl.dxil.h"
#include "shaders/resolve_msaa_depth_4x_ps.hlsl.dxil.h"
#include "shaders/resolve_msaa_depth_8x_ps.hlsl.dxil.h"
#include "shaders/derive_depth_stencil_2x_ps.hlsl.dxil.h"
#include "shaders/derive_depth_stencil_4x_ps.hlsl.dxil.h"
#include "shaders/derive_depth_stencil_8x_ps.hlsl.dxil.h"
#else
#include "shaders/blit_ps.hlsl.spirv.h"
#include "shaders/blit_fast_ps.hlsl.spirv.h"
#include "shaders/copy_depth_ps.hlsl.spirv.h"
#include "shaders/copy_depth_f24_ps.hlsl.spirv.h"
#include "shaders/copy_vs.hlsl.spirv.h"
#include "shaders/present_vs.hlsl.spirv.h"
#include "shaders/resolve_msaa_color_2x_ps.hlsl.spirv.h"
#include "shaders/resolve_msaa_color_4x_ps.hlsl.spirv.h"
#include "shaders/resolve_msaa_color_8x_ps.hlsl.spirv.h"
#include "shaders/resolve_msaa_depth_2x_ps.hlsl.spirv.h"
#include "shaders/resolve_msaa_depth_4x_ps.hlsl.spirv.h"
#include "shaders/resolve_msaa_depth_8x_ps.hlsl.spirv.h"
#endif

namespace plume {
#if defined(EOT_D3D12)
extern std::unique_ptr<RenderInterface> CreateD3D12Interface();
#else
extern std::unique_ptr<RenderInterface> CreateVulkanInterface();
#endif
}

namespace eot::gpu {

#if !defined(EOT_D3D12)
static void PlumeLogToRex(const char *message) {
  EOT_INFO("{}", message);
}
#endif

std::string g_custom_gpu_driver_id;
std::string g_gpu_first_frame_marker;

bool IsSafeCacheIdChar(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
         c == '_' || c == '-' || c == '.';
}

void SetCustomGpuDriverId(const std::string &id, const std::string &ready_marker_path) {
  std::string safe;
  for (char c : id) {
    if (safe.size() >= 64)
      break;
    safe.push_back(IsSafeCacheIdChar(c) ? c : '_');
  }
  g_custom_gpu_driver_id = std::move(safe);
  g_gpu_first_frame_marker = ready_marker_path;
  EOT_INFO("[gpu] custom Vulkan driver id for cache key: {} (first-frame sentinel '{}')",
           g_custom_gpu_driver_id.empty() ? std::string("<system>") : g_custom_gpu_driver_id,
           g_gpu_first_frame_marker);
}

bool IsAdreno6xxDevice(plume::RenderDevice *device) {
#if defined(__ANDROID__) && !defined(EOT_D3D12)
  if (!device)
    return false;
  const std::string name = device->getDescription().name;
  const size_t pos = name.find("Adreno");
  if (pos == std::string::npos)
    return false;
  for (size_t i = pos + 6; i < name.size(); ++i) {
    if (name[i] >= '0' && name[i] <= '9')
      return name[i] == '6';
  }
  return false;
#else
  (void)device;
  return false;
#endif
}

bool IsStockAdrenoDevice(plume::RenderDevice *device) {
#if defined(__ANDROID__) && !defined(EOT_D3D12)
  if (!device)
    return false;
  const u32 vendor = static_cast<u32>(device->getDescription().vendor);
  return vendor == 0x5143u && !plume::isAndroidCustomDriverActive();
#else
  (void)device;
  return false;
#endif
}

bool IsPowerVrDevice(plume::RenderDevice *device) {
  if (!device)
    return false;
  return static_cast<u32>(device->getDescription().vendor) == 0x1010u;
}

bool UsesDynamicSsboPath(plume::RenderDevice *device) {
#if defined(__ANDROID__) && !defined(EOT_D3D12)
  if (!device)
    return false;
  const auto &caps = device->getCapabilities();
  const u32 vendor = static_cast<u32>(device->getDescription().vendor);
  // Stock Adreno GLNext compilers fail on PSB64/OpBitcast/spec constants; Imagination PowerVR
  // (0x1010, e.g. Dimensity 7025 BXM-8-256) and any driver missing bufferDeviceAddress or
  // shaderInt64 cannot run PSB64 shaders at all. Route all of them through the validated
  // Logical GLSL450 + 3 read-only dynamic SSBO path (with fixed arrays when bindless=0).
  return IsStockAdrenoDevice(device) || vendor == 0x1010u ||
         !caps.bufferDeviceAddress || !caps.shaderInt64;
#else
  (void)device;
  return false;
#endif
}

bool IsAffectedStockAdreno618CrashDriver(plume::RenderDevice *device) {
#if defined(__ANDROID__) && !defined(EOT_D3D12)
  if (!device || plume::isAndroidCustomDriverActive())
    return false;
  auto *vk_dev = static_cast<plume::VulkanDevice *>(device);
  const auto &props = vk_dev->physicalDeviceProperties;
  return props.vendorID == 0x5143u && props.deviceID == 0x6010800u &&
         props.driverVersion == 0x801f6000u;
#else
  (void)device;
  return false;
#endif
}

void MarkFirstPresentedFrame() {
  if (g_gpu_first_frame_marker.empty())
    return;
  const std::string path = g_gpu_first_frame_marker;
  g_gpu_first_frame_marker.clear();
#if defined(__ANDROID__) && !defined(EOT_D3D12)
  if (!plume::isAndroidCustomDriverActive()) {
    EOT_WARN("[gpu] custom Vulkan driver was not active; leaving first-frame sentinel '{}' "
             "absent so the launcher reverts to System Default",
             path);
    return;
  }
#endif
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    EOT_WARN("[gpu] could not write first-frame sentinel '{}'", path);
    return;
  }
  out << "presented\n";
  out.flush();
  if (out.good())
    EOT_INFO("[gpu] first frame presented; wrote driver sentinel '{}'", path);
  else
    EOT_WARN("[gpu] first-frame sentinel write failed '{}'", path);
}

const std::string &CustomGpuDriverId() { return g_custom_gpu_driver_id; }

VideoState &state() {
  static VideoState s;
  return s;
}

std::string VulkanPipelineCachePath(VideoState &s, const std::filesystem::path &root,
                                    u32 *vendor_out = nullptr, u32 *device_out = nullptr,
                                    u32 *driver_out = nullptr) {
  u32 vendor = 0, device = 0, driver = 0;
#if !defined(EOT_D3D12)
  if (auto *vk_dev = static_cast<plume::VulkanDevice *>(s.device.get())) {
    const auto &props = vk_dev->physicalDeviceProperties;
    vendor = props.vendorID;
    device = props.deviceID;
    driver = props.driverVersion;
  }
#endif
  if (vendor_out)
    *vendor_out = vendor;
  if (device_out)
    *device_out = device;
  if (driver_out)
    *driver_out = driver;
  // Dynamic-SSBO v10: Logical GLSL450 + 3 read-only dynamic SSBOs + OpSwitch/OpBranchConditional/
  // OpReturnValue ID remap (fixes 312 spec=0 dangling-ID failures) + fixed arrays when bindless=0
  // (stock Adreno, PowerVR 0x1010, or missing BDA/Int64).
  // PSB64 v6: StripUnsafeRelaxedPrecision (fixes FP16 OpDot fog overflow -> white/gray trees)
  // + GuardSpirvLog2 for Log2(0.0) UB (Mali/custom drivers with full BDA+Int64).
  const char *cache_version = UsesDynamicSsboPath(s.device.get()) ? "v10" : "v6";
  std::string name = std::format("plume_vk_pipeline_cache_{}_{:04x}_{:04x}_{:08x}_{:016x}",
                                 cache_version, vendor, device, driver, s.pipeline_cache_caps_key);
  const std::string &custom = CustomGpuDriverId();
  if (!custom.empty())
    name += "_" + custom;
  return (root / "pso" / (name + ".bin")).string();
}

namespace {

float ChannelFromArgb(u32 argb, int shift) {
  return static_cast<float>((argb >> shift) & 0xFF) / 255.0f;
}

bool BuildNullTextureDescriptors(VideoState &s) {
  for (u32 i = 0; i < kNullTextureDescriptorCount; ++i) {
    plume::RenderTextureDesc desc;
    desc.width = 1;
    desc.height = 1;
    desc.depth = 1;
    desc.mipLevels = 1;
    desc.arraySize = 1;
    desc.format = plume::RenderFormat::R8G8B8A8_UNORM;
    desc.flags = plume::RenderTextureFlag::NONE;
    desc.committed = true;

    plume::RenderTextureViewDesc view_desc;
    view_desc.format = desc.format;
    view_desc.mipLevels = 1;
    view_desc.componentMapping = plume::RenderComponentMapping(
        plume::RenderSwizzle::ZERO, plume::RenderSwizzle::ZERO,
        plume::RenderSwizzle::ZERO, plume::RenderSwizzle::ONE);

    switch (i) {
    case kNullTexture2DDescriptorIndex:
      desc.dimension = plume::RenderTextureDimension::TEXTURE_2D;
      view_desc.dimension = plume::RenderTextureViewDimension::TEXTURE_2D;
      break;
    case kNullTexture3DDescriptorIndex:
      desc.dimension = plume::RenderTextureDimension::TEXTURE_3D;
      view_desc.dimension = plume::RenderTextureViewDimension::TEXTURE_3D;
      break;
    case kNullTextureCubeDescriptorIndex:
      desc.dimension = plume::RenderTextureDimension::TEXTURE_2D;
      desc.arraySize = 6;
      desc.flags = plume::RenderTextureFlag::CUBE;
      view_desc.dimension = plume::RenderTextureViewDimension::TEXTURE_CUBE;
      break;
    default:
      return false;
    }

    auto texture = CreateHostTexture(s.device.get(), desc, "null-descriptor");
    if (!texture) {
      EOT_ERROR("Create null texture descriptor {} failed", i);
      return false;
    }
    auto view = texture->createTextureView(view_desc);
    if (!view) {
      EOT_ERROR("Create null texture view {} failed", i);
      return false;
    }
    if (i == kNullTextureCubeDescriptorIndex && s.cube_descriptor_set) {
      auto *cube_view = view.get();
      for (u32 slot = 0; slot < s.cube_texture_count; ++slot) {
        if (slot < kNullTextureDescriptorCount)
          s.cube_descriptor_set->setTexture(slot, texture.get(),
                                            plume::RenderTextureLayout::SHADER_READ, cube_view);
      }
    } else {
      s.texture_descriptor_set->setTexture(i, texture.get(),
                                           plume::RenderTextureLayout::SHADER_READ,
                                           view.get());
    }
    s.null_textures[i] = std::move(texture);
    s.null_texture_views[i] = std::move(view);
  }
  return true;
}

// WoS port: Adreno 6xx (e.g. 618 on the Snapdragon 7-series phones) has roughly 1/3 of the
// pixel fill of Adreno 7xx/8xx. On a fresh install (the default 1.0 render scale, mobile preset)
// drop the internal 720p target to 540p so turnip/custom and stock drivers hold 60 FPS; any
// player-chosen scale or non-mobile preset is left untouched.
void ApplyAdreno6xxAutoProfile(VideoState &s) {
#if defined(__ANDROID__) && !defined(EOT_D3D12)
  if (!s.device)
    return;
  const std::string name = s.device->getDescription().name;
  const bool is_adreno_6xx = IsAdreno6xxDevice(s.device.get());
  const bool is_budget_mali =
      name.find("Mali-G57") != std::string::npos ||
      name.find("Mali-G52") != std::string::npos ||
      name.find("Mali-G31") != std::string::npos ||
      name.find("Mali-G51") != std::string::npos;
  if (!is_adreno_6xx && !is_budget_mali)
    return;
  const double scale = Settings::RenderScale();
  if (std::abs(scale - 1.0) > 0.005)
    return;  // player already picked a resolution scale
  const std::string preset = rex::cvar::GetFlagByName("wos.perf_preset");
  if (preset != "fast" && preset != "performance")
    return;  // legacy "performance" maps to canonical "fast"
  const char *desired = "0.75";
  const char *profile = is_adreno_6xx ? "Adreno 6xx" : "Budget Mali";
  if (auto set = REX_SETTINGS().SetText("wos.render_scale", desired); !set) {
    EOT_WARN("[gpu] {} auto profile: could not set wos.render_scale={}: {}",
             profile, desired, set.error().message);
  }
  if (!rex::cvar::SetFlagByName("eot_render_scale", desired)) {
    EOT_WARN("[gpu] {} auto profile: eot_render_scale rejected {}", profile, desired);
    return;
  }
  EOT_INFO("[gpu] {} auto profile ('{}'): render scale 1.00 -> 0.75 (540p internal, "
           "faster fill on mobile)", profile, name);
#endif
}

std::string DescribeBackend(plume::RenderDevice *device) {
#if defined(EOT_D3D12)
  auto *dev = static_cast<plume::D3D12Device *>(device);
  static const D3D_FEATURE_LEVEL kLevels[] = {
      D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0,
      D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
  D3D12_FEATURE_DATA_FEATURE_LEVELS levels = {};
  levels.NumFeatureLevels = static_cast<u32>(std::size(kLevels));
  levels.pFeatureLevelsRequested = kLevels;
  if (dev && dev->d3d &&
      dev->d3d->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &levels,
                                    sizeof(levels)) >= 0) {
    const u32 fl = static_cast<u32>(levels.MaxSupportedFeatureLevel);
    return std::format("D3D12 {}_{}", (fl >> 12) & 0xF, (fl >> 8) & 0xF);
  }
  return "D3D12";
#else
  (void)device;
  return "Vulkan";
#endif
}

}

namespace {
RENDERDOC_API_1_6_0 *g_rdoc = nullptr;
bool g_rdoc_capturing = false;
}

void RenderDocInit() {
  if (g_rdoc || Settings::RenderDocFrame() <= 0)
    return;
  const std::string dll = Settings::RenderDocDll();
#if defined(_WIN32)
  HMODULE mod = LoadLibraryA(dll.c_str());
  if (!mod) {
    EOT_ERROR("[rdc] LoadLibrary({}) failed ({})", dll, GetLastError());
    return;
  }
  auto get_api = reinterpret_cast<pRENDERDOC_GetAPI>(GetProcAddress(mod, "RENDERDOC_GetAPI"));
#else
  const std::string so = dll.ends_with(".dll") ? "librenderdoc.so" : dll;
  void *mod = ::dlopen(so.c_str(), RTLD_NOW | RTLD_NOLOAD);
  if (!mod)
    mod = ::dlopen(so.c_str(), RTLD_NOW);
  if (!mod) {
    EOT_ERROR("[rdc] dlopen({}) failed ({})", so, ::dlerror());
    return;
  }
  auto get_api = reinterpret_cast<pRENDERDOC_GetAPI>(::dlsym(mod, "RENDERDOC_GetAPI"));
#endif
  if (!get_api || !get_api(eRENDERDOC_API_Version_1_6_0, reinterpret_cast<void **>(&g_rdoc)) ||
      !g_rdoc) {
    EOT_ERROR("[rdc] RENDERDOC_GetAPI failed");
    g_rdoc = nullptr;
    return;
  }
  const std::string path = Settings::RenderDocPath();
  g_rdoc->SetCaptureFilePathTemplate(path.c_str());
  g_rdoc->SetCaptureOptionU32(eRENDERDOC_Option_CaptureCallstacks, 0);
  g_rdoc->SetCaptureOptionU32(eRENDERDOC_Option_RefAllResources, 1);
  int major = 0, minor = 0, patch = 0;
  g_rdoc->GetAPIVersion(&major, &minor, &patch);
  EOT_INFO("[rdc] RenderDoc {}.{}.{} loaded from {}; capturing guest frame {} to {}", major,
           minor, patch, dll, Settings::RenderDocFrame(), path);
}

void RenderDocFrameBoundary(u64 guest_frame_just_presented) {
  if (!g_rdoc)
    return;
  const u64 target = static_cast<u64>(Settings::RenderDocFrame());
  if (!g_rdoc_capturing && guest_frame_just_presented + 1 == target) {
    g_rdoc->StartFrameCapture(nullptr, nullptr);
    g_rdoc_capturing = true;
    EOT_INFO("[rdc] StartFrameCapture before guest frame {}", target);
  } else if (g_rdoc_capturing && guest_frame_just_presented == target) {
    const u32 ok = g_rdoc->EndFrameCapture(nullptr, nullptr);
    g_rdoc_capturing = false;
    u32 count = g_rdoc->GetNumCaptures();
    char name[512] = {};
    u32 len = sizeof(name);
    if (count)
      g_rdoc->GetCapture(count - 1, name, &len, nullptr);
    EOT_INFO("[rdc] EndFrameCapture after guest frame {} -> ok={} captures={} last={}", target,
             ok, count, name);
  }
}

static float HalfToFloat(u16 h) {
  const u32 sign = (h >> 15) & 1, exp = (h >> 10) & 0x1F, man = h & 0x3FF;
  u32 bits;
  if (exp == 0) {
    if (!man) {
      bits = sign << 31;
    } else {
      u32 e = 127 - 15 + 1, m = man;
      while (!(m & 0x400)) { m <<= 1; --e; }
      bits = (sign << 31) | (e << 23) | ((m & 0x3FF) << 13);
    }
  } else if (exp == 31) {
    bits = (sign << 31) | 0x7F800000u | (man << 13);
  } else {
    bits = (sign << 31) | ((exp - 15 + 127) << 23) | (man << 13);
  }
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}

// Decodes one unsigned float channel of VK_FORMAT_B10G11R11_UFLOAT_PACK32 (5-bit exponent, bias 15).
static float UnpackUFloat5(u32 val, u32 man_bits) {
  const u32 man_mask = (1u << man_bits) - 1u;
  const u32 exp = (val >> man_bits) & 0x1Fu;
  const u32 man = val & man_mask;
  const u32 shift = 23u - man_bits;
  u32 bits;
  if (exp == 0u) {
    if (!man) {
      bits = 0u;
    } else {
      u32 e = 127u - 15u + 1u, m = man;
      while (!(m & (1u << man_bits))) { m <<= 1; --e; }
      bits = (e << 23) | ((m & man_mask) << shift);
    }
  } else if (exp == 31u) {
    bits = 0x7F800000u | (man << shift);
  } else {
    bits = ((exp - 15u + 127u) << 23) | (man << shift);
  }
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}

static void DecodeR11G11B10Float(u32 packed, float out[4]) {
  out[0] = UnpackUFloat5(packed & 0x7FFu, 6u);
  out[1] = UnpackUFloat5((packed >> 11) & 0x7FFu, 6u);
  out[2] = UnpackUFloat5((packed >> 22) & 0x3FFu, 5u);
  out[3] = 1.0f;
}

bool LogHostTextureStatsLocked(VideoState &s, HostTexture &host, const char *label) {
#if defined(EOT_D3D12)
  (void)s; (void)host; (void)label;
  return false;
#else
  if (!s.command_list_open || !host.texture || host.isDepth || host.sampleCount > 1)
    return false;
  const bool half = host.format == plume::RenderFormat::R16G16B16A16_FLOAT;
  const bool unorm8 = host.format == plume::RenderFormat::R8G8B8A8_UNORM;
  if (!half && !unorm8) {
    EOT_INFO("[stats] {}: host format {} not read back", label, static_cast<u32>(host.format));
    return false;
  }
  const u32 w = host.width, h = host.height, bpp = half ? 8u : 4u;
  auto readback = CreateHostBuffer(s.device.get(),
                                   plume::RenderBufferDesc::ReadbackBuffer(u64(w) * h * bpp), "stats-readback");
  if (!readback)
    return false;
  auto *cmd = s.command_list;
  TransitionLocked(s, host, plume::RenderTextureLayout::COPY_SOURCE);
  VkBufferImageCopy region{};
  region.bufferRowLength = w;
  region.bufferImageHeight = h;
  region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.imageExtent = {w, h, 1};
  vkCmdCopyImageToBuffer(static_cast<plume::VulkanCommandList *>(cmd)->vk,
                         static_cast<plume::VulkanTexture *>(host.texture.get())->vk,
                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         static_cast<plume::VulkanBuffer *>(readback.get())->vk, 1, &region);
  s.bound_pipeline = nullptr;
  s.bound_framebuffer = nullptr;
  const u32 cur = s.recording_slot();
  SubmitOpenListLocked(s);
  s.queue->waitForCommandFence(s.fences[cur].get());
  s.command_list_submitted[cur] = false;
  const auto *src = static_cast<const u8 *>(readback->map());
  if (src) {
    double mn[4], mx[4], sum[4] = {};
    u64 nan[4] = {}, inf[4] = {};
    for (int c = 0; c < 4; ++c) { mn[c] = 1e30; mx[c] = -1e30; }
    auto texel = [&](u32 x, u32 y, float out[4]) {
      const u8 *p = src + (u64(y) * w + x) * bpp;
      for (int c = 0; c < 4; ++c) {
        if (half) {
          u16 v;
          std::memcpy(&v, p + 2 * c, 2);
          out[c] = HalfToFloat(v);
        } else {
          out[c] = p[c] / 255.0f;
        }
      }
    };
    for (u32 y = 0; y < h; ++y)
      for (u32 x = 0; x < w; ++x) {
        float v[4];
        texel(x, y, v);
        for (int c = 0; c < 4; ++c) {
          if (std::isnan(v[c])) { ++nan[c]; continue; }
          if (std::isinf(v[c])) { ++inf[c]; continue; }
          mn[c] = std::min<double>(mn[c], v[c]);
          mx[c] = std::max<double>(mx[c], v[c]);
          sum[c] += v[c];
        }
      }
    const double n = double(w) * h;
    float a[4], b[4], c4[4];
    texel(0, 0, a);
    texel(w / 2, h / 2, b);
    texel(w - 1, h - 1, c4);
    EOT_INFO("[stats] {} {}x{}: mean ({:.4g} {:.4g} {:.4g} {:.4g}) min ({:.4g} {:.4g} {:.4g} {:.4g}) max ({:.4g} "
             "{:.4g} {:.4g} {:.4g}) nan {}/{}/{}/{} inf {}/{}/{}/{} | (0,0) ({:.4g} {:.4g} {:.4g} {:.4g}) mid ({:.4g} "
             "{:.4g} {:.4g} {:.4g}) last ({:.4g} {:.4g} {:.4g} {:.4g})",
             label, w, h, sum[0] / n, sum[1] / n, sum[2] / n, sum[3] / n, mn[0], mn[1], mn[2], mn[3], mx[0], mx[1],
             mx[2], mx[3], nan[0], nan[1], nan[2], nan[3], inf[0], inf[1], inf[2], inf[3], a[0], a[1], a[2], a[3],
             b[0], b[1], b[2], b[3], c4[0], c4[1], c4[2], c4[3]);
    readback->unmap();
  }
  ParkBuffer(s, std::move(readback));
  BeginCommandList(s);
  return src != nullptr;
#endif
}

void ProbeHostTextureRegionLocked(VideoState &s, HostTexture &host, const char *label, u32 x,
                                  u32 y, u32 req_w, u32 req_h, bool luminance) {
#if defined(EOT_D3D12)
  (void)s; (void)host; (void)label; (void)x; (void)y; (void)req_w; (void)req_h;
  (void)luminance;
#else
  if (!host.texture) {
    EOT_INFO("[pixel-probe] {}: no host texture", label);
    return;
  }
  if (!s.command_list_open)
    BeginCommandList(s);
  const bool half = host.format == plume::RenderFormat::R16G16B16A16_FLOAT;
  const bool r11g11b10 = host.format == plume::RenderFormat::R11G11B10_FLOAT;
  const bool unorm8 = host.format == plume::RenderFormat::R8G8B8A8_UNORM ||
                      host.format == plume::RenderFormat::R8G8B8A8_UNORM_SRGB;
  const bool depth32 = host.format == plume::RenderFormat::D32_FLOAT ||
                       host.format == plume::RenderFormat::D32_FLOAT_S8_UINT;
  if ((!half && !r11g11b10 && !unorm8 && !depth32) || host.sampleCount > 1) {
    EOT_INFO("[pixel-probe] {}: unsupported host format {} ({}x{} samples {})", label,
             static_cast<u32>(host.format), host.width, host.height, host.sampleCount);
    return;
  }
  x = std::min(x, host.width - 1);
  y = std::min(y, host.height - 1);
  const u32 w = std::max(1u, std::min(req_w, host.width - x));
  const u32 h = std::max(1u, std::min(req_h, host.height - y));
  // Per Vulkan spec (Copying Data Between Images and Buffers), copying ONLY
  // VK_IMAGE_ASPECT_DEPTH_BIT from D32_SFLOAT_S8_UINT packs tightly as 4-byte float32 texels,
  // not 8-byte depth+stencil blocks. Using 8 bytes skipped every odd pixel and read trailing
  // zeros (producing exact W*H/2 zeros and avg 0.49005 in depth32 pixel-probe logs).
  const u32 bpp = memo::DepthAspectReadbackBpp(half);
  auto readback = CreateHostBuffer(s.device.get(), plume::RenderBufferDesc::ReadbackBuffer(u64(w) * h * bpp),
                                   "pixel-probe-readback");
  if (!readback) {
    EOT_INFO("[pixel-probe] {}: readback buffer allocation failed", label);
    return;
  }
  auto *cmd = s.command_list;
  TransitionLocked(s, host, plume::RenderTextureLayout::COPY_SOURCE);
  VkBufferImageCopy region{};
  region.bufferRowLength = w;
  region.bufferImageHeight = h;
  region.imageOffset = {static_cast<i32>(x), static_cast<i32>(y), 0};
  region.imageSubresource = {depth32 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0,
                             0, 1};
  region.imageExtent = {w, h, 1};
  vkCmdCopyImageToBuffer(static_cast<plume::VulkanCommandList *>(cmd)->vk,
                         static_cast<plume::VulkanTexture *>(host.texture.get())->vk,
                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         static_cast<plume::VulkanBuffer *>(readback.get())->vk, 1, &region);
  s.bound_pipeline = nullptr;
  s.bound_framebuffer = nullptr;
  const u32 cur = s.recording_slot();
  SubmitOpenListLocked(s);
  s.queue->waitForCommandFence(s.fences[cur].get());
  s.command_list_submitted[cur] = false;
  const auto *src = static_cast<const u8 *>(readback->map());
  if (src) {
    if (depth32) {
      double mn = 1e30, mx = -1e30, sum = 0.0;
      u64 nan = 0, inf = 0, zero = 0, one = 0;
      for (u32 yy = 0; yy < h; ++yy) {
        for (u32 xx = 0; xx < w; ++xx) {
          const u8 *p = src + (u64(yy) * w + xx) * bpp;
          float d = 0.0f;
          std::memcpy(&d, p, 4);
          if (std::isnan(d)) {
            ++nan;
            continue;
          }
          if (std::isinf(d)) {
            ++inf;
            continue;
          }
          if (d == 0.0f)
            ++zero;
          if (d == 1.0f)
            ++one;
          mn = std::min<double>(mn, d);
          mx = std::max<double>(mx, d);
          sum += d;
        }
      }
      const double n = double(w) * h;
      EOT_INFO("[pixel-probe] {} fmt={} depth region ({},{}) {}x{} of {}x{}: avg {:.5g} min {:.5g} "
               "max {:.5g} nan {} inf {} zero {} one {}",
               label, static_cast<u32>(host.format), x, y, w, h, host.width, host.height,
               sum / n, mn, mx, nan, inf, zero, one);
    } else {
      double mn[4], mx[4], sum[4] = {};
      u64 nan[4] = {};
      double lsum = 0.0, lmin = 1e30, lmax = -1e30;
      u64 lnan = 0;
      for (int c = 0; c < 4; ++c) {
        mn[c] = 1e30;
        mx[c] = -1e30;
      }
      for (u32 yy = 0; yy < h; ++yy) {
        for (u32 xx = 0; xx < w; ++xx) {
          const u8 *p = src + (u64(yy) * w + xx) * bpp;
          float v[4];
          if (r11g11b10) {
            u32 packed = 0;
            std::memcpy(&packed, p, 4);
            DecodeR11G11B10Float(packed, v);
          }
          for (int c = 0; c < 4; ++c) {
            if (half) {
              u16 raw = 0;
              std::memcpy(&raw, p + 2 * c, 2);
              v[c] = HalfToFloat(raw);
            } else if (!r11g11b10) {
              v[c] = p[c] / 255.0f;
            }
            if (std::isnan(v[c])) {
              ++nan[c];
              v[c] = 0.0f;
              continue;
            }
            if (std::isinf(v[c]))
              continue;
            mn[c] = std::min<double>(mn[c], v[c]);
            mx[c] = std::max<double>(mx[c], v[c]);
            sum[c] += v[c];
          }
          if (luminance) {
            if (std::isnan(v[0]) || std::isnan(v[1]) || std::isnan(v[2])) {
              ++lnan;
            } else {
              const double lum = 0.2126 * v[0] + 0.7152 * v[1] + 0.0722 * v[2];
              lsum += lum;
              lmin = std::min(lmin, lum);
              lmax = std::max(lmax, lum);
            }
          }
        }
      }
      const double n = double(w) * h;
      EOT_INFO("[pixel-probe] {} fmt={} region ({},{}) {}x{} of {}x{}: avg rgba ({:.4g} {:.4g} {:.4g} "
               "{:.4g}) min ({:.4g} {:.4g} {:.4g} {:.4g}) max ({:.4g} {:.4g} {:.4g} {:.4g}) nan {}/{}/{}/{}"
               "{}",
               label, static_cast<u32>(host.format), x, y, w, h, host.width, host.height, sum[0] / n,
               sum[1] / n, sum[2] / n, sum[3] / n, mn[0], mn[1], mn[2], mn[3], mx[0], mx[1], mx[2],
               mx[3], nan[0], nan[1], nan[2], nan[3],
               luminance ? std::format(" lum avg {:.4g} min {:.4g} max {:.4g} nan {}", lsum / n, lmin,
                                       lmax, lnan)
                          : std::string());
    }
    readback->unmap();
  }
  ParkBuffer(s, std::move(readback));
  BeginCommandList(s);
#endif
}

bool DumpHostTextureLocked(VideoState &s, HostTexture &host, const char *path, float scale,
                           u32 lut_index, u32 swizzle, u32 shrink) {
  if (!s.command_list_open || !host.texture || !path)
    return false;
  auto *cmd = s.command_list;
  // WoS port (fix107): shrink > 1 renders straight into a w/shrink x h/shrink target, and the
  // target, its framebuffer and the readback buffer are kept and reused (we wait for the GPU
  // before reading, so reuse is safe). Before, every per-draw dump made a full-size 8 MB
  // readback buffer that was only parked, and a 2000-draw capture ran the GPU heap dry.
  const u32 k = std::max(1u, shrink);
  const u32 w = std::max(1u, host.width / k), h = std::max(1u, host.height / k);
  const u32 row = ((w * 4 + 255) / 256) * 256;
  struct DumpTarget {
    HostTexture tex;
    std::unique_ptr<plume::RenderFramebuffer> fb;
  };
  static DumpTarget targets[4];
  static u32 next_victim = 0;
  static std::unique_ptr<plume::RenderBuffer> readback;
  static u64 readback_size = 0;
  DumpTarget *slot = nullptr;
  for (auto &t : targets)
    if (t.tex.texture && t.fb && t.tex.width == w && t.tex.height == h)
      slot = &t;
  if (!slot) {
    slot = &targets[next_victim++ % 4];
    if (slot->fb)
      ParkFramebuffer(s, std::move(slot->fb));
    ParkHostTexture(s, slot->tex);
    plume::RenderTextureDesc td;
    td.dimension = plume::RenderTextureDimension::TEXTURE_2D;
    td.width = w;
    td.height = h;
    td.depth = 1;
    td.mipLevels = 1;
    td.arraySize = 1;
    td.format = plume::RenderFormat::R8G8B8A8_UNORM;
    td.flags = plume::RenderTextureFlag::RENDER_TARGET;
    td.committed = true;
    slot->tex.texture = CreateHostTexture(s.device.get(), td, "dump-target");
    slot->tex.format = td.format;
    slot->tex.width = w;
    slot->tex.height = h;
    slot->tex.mipLevels = 1;
    slot->tex.layout = plume::RenderTextureLayout::UNKNOWN;
    slot->tex.renderable = true;
    if (!slot->tex.texture)
      return false;
    const plume::RenderTexture *colors[1] = {slot->tex.texture.get()};
    plume::RenderFramebufferDesc fd(colors, 1);
    slot->fb = s.device->createFramebuffer(fd);
  }
  HostTexture &target = slot->tex;
  auto &target_fb = slot->fb;
  if (!target_fb)
    return false;
  const u64 need = u64(row) * h;
  if (!readback || readback_size < need) {
    if (readback)
      ParkBuffer(s, std::move(readback));
    readback = CreateHostBuffer(s.device.get(), plume::RenderBufferDesc::ReadbackBuffer(need),
                                "dump-readback");
    readback_size = readback ? need : 0;
  }
  if (!readback)
    return false;
  auto *fb = target_fb.get();

  TransitionLocked(s, host, plume::RenderTextureLayout::SHADER_READ);
  const u32 src_index = swizzle == kIdentityFetchSwizzle
                            ? BindTextureSRVLocked(s, host)
                            : BindTextureSRVSwizzledLocked(s, host, swizzle);
  if (src_index == kInvalidDescriptorIndex)
    return false;
  TransitionLocked(s, target, plume::RenderTextureLayout::COLOR_WRITE);
  cmd->setFramebuffer(fb);
  plume::RenderViewport vp(0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f);
  plume::RenderRect sc(0, 0, static_cast<i32>(w), static_cast<i32>(h));
  cmd->setViewports(&vp, 1);
  cmd->setScissors(&sc, 1);
  cmd->setPipeline(GetBlitPipeline(s, plume::RenderFormat::R8G8B8A8_UNORM));
  CopyPushConstants pc;
  pc.resourceDescriptorIndex = src_index;
  pc.resourceDescriptorIndex2 = lut_index != kInvalidDescriptorIndex ? lut_index : 0u;
  pc.param0 = scale;
  pc.param1 = lut_index != kInvalidDescriptorIndex ? 2.0f : 1.0f;
  cmd->setGraphicsPushConstants(kCopyPushConstantRangeIndex, &pc, kCopyPushConstantByteOffset,
                                sizeof(pc));
  cmd->drawInstanced(3, 1, 0, 0);
  TransitionLocked(s, target, plume::RenderTextureLayout::COPY_SOURCE);
#if defined(EOT_D3D12)
  {
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = static_cast<plume::D3D12Buffer *>(readback.get())->d3d;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Offset = 0;
    dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    dst.PlacedFootprint.Footprint.Width = w;
    dst.PlacedFootprint.Footprint.Height = h;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = row;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = static_cast<plume::D3D12Texture *>(target.texture.get())->d3d;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    static_cast<plume::D3D12CommandList *>(cmd)->d3d->CopyTextureRegion(&dst, 0, 0, 0, &src,
                                                                        nullptr);
  }
#else
  {
    VkBufferImageCopy region{};
    region.bufferOffset = 0;
    region.bufferRowLength = row / 4;
    region.bufferImageHeight = h;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {w, h, 1};
    vkCmdCopyImageToBuffer(static_cast<plume::VulkanCommandList *>(cmd)->vk,
                           static_cast<plume::VulkanTexture *>(target.texture.get())->vk,
                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, static_cast<plume::VulkanBuffer *>(readback.get())->vk,
                           1, &region);
  }
#endif
  s.bound_pipeline = nullptr;
  s.bound_framebuffer = nullptr;

  const u32 cur = s.recording_slot();
  SubmitOpenListLocked(s);
  s.queue->waitForCommandFence(s.fences[cur].get());
  s.command_list_submitted[cur] = false;
  const auto *src = static_cast<const u8 *>(readback->map());
  bool ok = false;
  if (src) {
    if (FILE *f = std::fopen(path, "wb")) {
      std::fprintf(f, "P6\n%u %u\n255\n", w, h);
      std::vector<u8> line(u64(w) * 3);
      for (u32 y = 0; y < h; ++y) {
        const u8 *p = src + u64(y) * row;
        for (u32 x = 0; x < w; ++x) {
          line[x * 3 + 0] = p[x * 4 + 0];
          line[x * 3 + 1] = p[x * 4 + 1];
          line[x * 3 + 2] = p[x * 4 + 2];
        }
        std::fwrite(line.data(), 1, line.size(), f);
      }
      std::fclose(f);
      ok = true;
    }
    readback->unmap();
  }
  BeginCommandList(s);
  EOT_INFO("[dump] {} {}x{} scale {} -> {}", ok ? "wrote" : "FAILED", w, h, scale, path);
  return ok;
}

// WoS port (fix45): one mip level / array layer of a host texture, raw (block-compressed
// stays compressed), for offline decoding - whether the city's lower mips and the IBL cube's
// faces hold what the guest has. Vulkan only. bytes_per_block 8/16 for BC1/BC2-3, 4 = RGBA8.
bool DumpHostTextureLevelRawLocked(VideoState &s, HostTexture &host, u32 level, u32 layer,
                                   u32 bytes_per_block, bool block_compressed, const char *path) {
#if defined(EOT_D3D12)
  (void)s; (void)host; (void)level; (void)layer; (void)bytes_per_block; (void)block_compressed;
  (void)path;
  return false;
#else
  if (!s.command_list_open || !host.texture || !path || level >= host.mipLevels ||
      layer >= std::max(1u, host.arraySize))
    return false;
  const u32 w = std::max(1u, host.width >> level), h = std::max(1u, host.height >> level);
  const u32 bw = block_compressed ? (w + 3) / 4 : w, bh = block_compressed ? (h + 3) / 4 : h;
  const u64 bytes = u64(bw) * bh * bytes_per_block;
  if (!bytes || bytes > (8ull << 20))
    return false;
  auto readback =
      CreateHostBuffer(s.device.get(), plume::RenderBufferDesc::ReadbackBuffer(bytes), "mip-readback");
  if (!readback)
    return false;
  auto *cmd = s.command_list;
  const plume::RenderTextureLayout old_layout = host.layout;
  TransitionLocked(s, host, plume::RenderTextureLayout::COPY_SOURCE);
  VkBufferImageCopy region{};
  region.bufferOffset = 0;
  region.bufferRowLength = 0;
  region.bufferImageHeight = 0;
  region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, 1};
  region.imageExtent = {w, h, 1};
  vkCmdCopyImageToBuffer(static_cast<plume::VulkanCommandList *>(cmd)->vk,
                         static_cast<plume::VulkanTexture *>(host.texture.get())->vk,
                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         static_cast<plume::VulkanBuffer *>(readback.get())->vk, 1, &region);
  if (old_layout != plume::RenderTextureLayout::UNKNOWN)
    TransitionLocked(s, host, old_layout);
  s.bound_pipeline = nullptr;
  s.bound_framebuffer = nullptr;
  const u32 cur = s.recording_slot();
  SubmitOpenListLocked(s);
  s.queue->waitForCommandFence(s.fences[cur].get());
  s.command_list_submitted[cur] = false;
  bool ok = false;
  if (const auto *src = static_cast<const u8 *>(readback->map())) {
    if (FILE *f = std::fopen(path, "wb")) {
      std::fwrite(src, 1, bytes, f);
      std::fclose(f);
      ok = true;
    }
    readback->unmap();
  }
  ParkBuffer(s, std::move(readback));
  BeginCommandList(s);
  return ok;
#endif
}

namespace {

#if defined(_WIN32)
struct PhysicalCore {
  u32 efficiency;
  KAFFINITY mask;
  u32 group;
};

std::vector<PhysicalCore> EnumeratePhysicalCores() {
  std::vector<PhysicalCore> cores;
  DWORD length = 0;
  GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &length);
  if (!length)
    return cores;
  std::vector<u8> buffer(length);
  if (!GetLogicalProcessorInformationEx(
          RelationProcessorCore,
          reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(buffer.data()), &length))
    return cores;
  for (DWORD off = 0; off < length;) {
    auto *e = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(buffer.data() + off);
    if (e->Relationship == RelationProcessorCore && e->Processor.GroupCount >= 1)
      cores.push_back({e->Processor.EfficiencyClass, e->Processor.GroupMask[0].Mask,
                       e->Processor.GroupMask[0].Group});
    off += e->Size;
  }
  std::stable_sort(cores.begin(), cores.end(), [](const PhysicalCore &a, const PhysicalCore &b) {
    return a.efficiency > b.efficiency;
  });
  return cores;
}
#elif defined(__linux__)
u64 ReadCpuFrequencyKhz(int cpu) {
  auto read_u64 = [](const std::string &path) -> u64 {
    std::ifstream in(path);
    u64 v = 0;
    if (in >> v)
      return v;
    return 0;
  };
  const std::string prefix = "/sys/devices/system/cpu/cpu" + std::to_string(cpu);
  if (const u64 f = read_u64(prefix + "/cpufreq/cpuinfo_max_freq"))
    return f;
  if (const u64 f = read_u64(prefix + "/cpufreq/scaling_max_freq"))
    return f;
  if (const u64 cap = read_u64(prefix + "/cpu_capacity"))
    return cap;
  return 0;
}

std::vector<std::vector<int>> EnumeratePhysicalCores() {
  struct RankedCore {
    u64 score = 0;
    int cpu = 0;
    std::vector<int> siblings;
  };
  std::vector<RankedCore> ranked;
  for (int cpu = 0; cpu < 1024; ++cpu) {
    const std::string base = "/sys/devices/system/cpu/cpu" + std::to_string(cpu) + "/topology/";
    std::ifstream in(base + "core_cpus_list");
    if (!in)
      in.open(base + "thread_siblings_list");
    if (!in)
      break;
    std::string list;
    std::getline(in, list);
    std::vector<int> set;
    size_t pos = 0;
    while (pos < list.size()) {
      size_t end = list.find(',', pos);
      if (end == std::string::npos)
        end = list.size();
      const std::string item = list.substr(pos, end - pos);
      const size_t dash = item.find('-');
      const int lo = std::atoi(item.c_str());
      const int hi = dash == std::string::npos ? lo : std::atoi(item.c_str() + dash + 1);
      for (int c = lo; c <= hi && c < 1024; ++c)
        set.push_back(c);
      pos = end + 1;
    }
    if (set.empty() || set.front() != cpu)
      continue;
    ranked.push_back({ReadCpuFrequencyKhz(cpu), cpu, std::move(set)});
  }
#if defined(__ANDROID__)
  // On big.LITTLE / tri-cluster Android SoCs, cpu0..cpu3 are efficiency cores and cpu4..cpu7
  // are performance/prime cores. Sort fastest-first so core indices 1 & 2 land on big cores.
  std::stable_sort(ranked.begin(), ranked.end(), [](const RankedCore &a, const RankedCore &b) {
    if (a.score != b.score)
      return a.score > b.score;
    return a.cpu > b.cpu;
  });
#endif
  std::vector<std::vector<int>> cores;
  cores.reserve(ranked.size());
  for (auto &rc : ranked)
    cores.push_back(std::move(rc.siblings));
  return cores;
}
#endif

}

u32 PhysicalCoreCount() {
  static const u32 count = [] {
    u32 n = 0;
#if defined(_WIN32) || defined(__linux__)
    n = static_cast<u32>(EnumeratePhysicalCores().size());
#elif defined(__APPLE__)
    int cores = 0;
    size_t len = sizeof(cores);
    if (::sysctlbyname("hw.physicalcpu", &cores, &len, nullptr, 0) == 0 && cores > 0)
      n = static_cast<u32>(cores);
#endif
    if (n == 0) {
      const u32 hw = std::max(1u, std::thread::hardware_concurrency());
      n = std::max(1u, (hw + 1) / 2);
    }
    return n;
  }();
  return count;
}

thread_local bool g_thread_sleeps_precisely = false;

bool PinThreadToPhysicalCore(u32 core, const char *what) {
#if defined(_WIN32)
  const std::vector<PhysicalCore> cores = EnumeratePhysicalCores();
  if (cores.size() < 8)
    return false;
  if (core >= cores.size() || cores[core].group != 0 || !cores[core].mask)
    return false;
  if (!SetThreadAffinityMask(GetCurrentThread(), cores[core].mask))
    return false;
  EOT_INFO("[gpu] {} pinned to physical core {} (logical mask {:#x} of {} cores)", what, core,
           static_cast<u64>(cores[core].mask), cores.size());
  return true;
#elif defined(__linux__)
  const std::vector<std::vector<int>> cores = EnumeratePhysicalCores();
  if (cores.size() < 8 || core >= cores.size())
    return false;
  cpu_set_t mask;
  CPU_ZERO(&mask);
  for (int c : cores[core])
    CPU_SET(c, &mask);
  if (::sched_setaffinity(0, sizeof(mask), &mask) != 0)
    return false;
  const int primary_cpu = cores[core].empty() ? -1 : cores[core].front();
  const u64 freq_khz = primary_cpu >= 0 ? ReadCpuFrequencyKhz(primary_cpu) : 0;
  EOT_INFO("[gpu] {} pinned to physical core {} (cpu {}, max {} MHz, {} logical CPUs of {} cores)",
           what, core, primary_cpu, freq_khz / 1000, cores[core].size(), cores.size());
  return true;
#elif defined(__APPLE__)
  (void)core;
  mach_timebase_info_data_t tb{};
  mach_timebase_info(&tb);
  const f64 ticks_per_ns = static_cast<f64>(tb.denom) / static_cast<f64>(tb.numer);
  auto ticks = [&](f64 ms) { return static_cast<u32>(ms * 1e6 * ticks_per_ns); };
  thread_time_constraint_policy_data_t policy{};
  policy.period = ticks(1000.0 / 60.0);
  policy.computation = ticks(5.0);
  policy.constraint = ticks(12.0);
  policy.preemptible = 1;
  const kern_return_t kr =
      thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY,
                        reinterpret_cast<thread_policy_t>(&policy), THREAD_TIME_CONSTRAINT_POLICY_COUNT);
  if (kr != KERN_SUCCESS) {
    EOT_WARN("[gpu] {}: the realtime scheduling class was refused ({}); its sleeps will run late", what,
             static_cast<int>(kr));
    return false;
  }
  g_thread_sleeps_precisely = true;
  EOT_INFO("[gpu] {} takes the realtime scheduling class (5 ms of every 16.7, pre-emptible)", what);
  return true;
#elif defined(__PROSPERO__)
  // WoS port (fix46): the console is FreeBSD - none of the branches above applied, so
  // nothing was ever pinned. The render thread (core 2 here) takes the CPU of the title's
  // layout (wos_ps5_threads.cpp, wos_cpu_layout); the game's own threads are placed
  // there by name, so the guest rendering thread (core 1) is left to it.
  if (core != 2)
    return false;
  const int cpu = wos_cpu_layout_render_cpu();
  if (cpu < 0)
    return false;
  cpuset_t set;
  CPU_ZERO(&set);
  CPU_SET(cpu, &set);
  if (ps5_pthread_setaffinity_np(pthread_self(), sizeof set, &set) != 0) {
    EOT_WARN("[gpu] {}: pinning to CPU {} was refused", what, cpu);
    return false;
  }
  EOT_INFO("[gpu] {} pinned to CPU {} (its twin CPU {} left free)", what, cpu, cpu ^ 1);
  return true;
#else
  (void)core;
  (void)what;
  return false;
#endif
}

bool ThreadSleepsPrecisely() { return g_thread_sleeps_precisely; }

f64 PerfMsPerTickSlow() {
  static const f64 ms_per_tick = [] {
    const auto s0 = std::chrono::steady_clock::now();
    const u64 t0 = PerfNow();
    auto s1 = s0;
    do {
      s1 = std::chrono::steady_clock::now();
    } while (std::chrono::duration<f64, std::milli>(s1 - s0).count() < 2.0);
    const u64 t1 = PerfNow();
    return std::chrono::duration<f64, std::milli>(s1 - s0).count() /
           static_cast<f64>(std::max<u64>(1, t1 - t0));
  }();
  g_perf_ms_per_tick = ms_per_tick;
  return ms_per_tick;
}

void DrainHostDebugMessages(VideoState &s, const char *phase) {
#if defined(EOT_D3D12)
  auto *dev = static_cast<plume::D3D12Device *>(s.device.get());
  if (!dev || !dev->d3d)
    return;
  static ID3D12InfoQueue *queue = nullptr;
  static bool probed = false;
  if (!probed) {
    probed = true;
    if (FAILED(dev->d3d->QueryInterface(IID_PPV_ARGS(&queue))))
      queue = nullptr;
  }
  if (!queue)
    return;
  const UINT64 count = queue->GetNumStoredMessages();
  static std::unordered_map<int, u32> per_id;
  for (UINT64 i = 0; i < count; ++i) {
    SIZE_T len = 0;
    if (FAILED(queue->GetMessage(i, nullptr, &len)) || len == 0)
      continue;
    std::vector<char> buf(len);
    auto *msg = reinterpret_cast<D3D12_MESSAGE *>(buf.data());
    if (FAILED(queue->GetMessage(i, msg, &len)))
      continue;
    if (msg->Severity == D3D12_MESSAGE_SEVERITY_INFO ||
        msg->Severity == D3D12_MESSAGE_SEVERITY_MESSAGE)
      continue;
    const u32 n = per_id[static_cast<int>(msg->ID)]++;
    if (n < 4 || (n & (n - 1)) == 0) {
      EOT_WARN("[d3d12-debug] ({}) sev={} id={} x{}: {}", phase ? phase : "?",
               static_cast<int>(msg->Severity), static_cast<int>(msg->ID), n + 1,
               msg->pDescription ? msg->pDescription : "");
    }
  }
  queue->ClearStoredMessages();
  const HRESULT removed = dev->d3d->GetDeviceRemovedReason();
  static bool removed_logged = false;
  if (FAILED(removed) && !removed_logged) {
    removed_logged = true;
    EOT_ERROR("[d3d12] DEVICE REMOVED during {}: reason {:#x} (0x887a0006=hung, "
              "0x887a0005=removed, 0x887a0007=reset, 0x887a0020=internal error, "
              "0x887a0001=invalid call) at guest frame {}",
              phase ? phase : "?", static_cast<u32>(removed), s.guest_frames);
  }
#else
  (void)s;
  (void)phase;
#endif
}

plume::RenderColor ArgbToRenderColor(u32 argb) {
  return plume::RenderColor(ChannelFromArgb(argb, 16), ChannelFromArgb(argb, 8),
                            ChannelFromArgb(argb, 0), ChannelFromArgb(argb, 24));
}

bool DiagShouldLog(u64 site, u32 *n_out) {
  *n_out = 0;
  if (Settings::DiagVerbosity() < 1)
    return false;
  using Clock = std::chrono::steady_clock;
  struct DiagState {
    u64 site = 0;
    u32 count = 0;
    Clock::time_point last_log{};
  };
  static std::mutex m;
  static DiagState states[4096];
  std::lock_guard lock(m);
  u64 h = site * 0x9E3779B97F4A7C15ull;
  h ^= h >> 29;
  DiagState &st = states[h & 4095];
  if (st.site != site) {
    st.site = site;
    st.count = 0;
    st.last_log = Clock::time_point{};
  }
  const u32 n = st.count++;
  *n_out = n;
  const auto now = Clock::now();
  if (n == 0 || now - st.last_log >= std::chrono::seconds(1)) {
    st.last_log = now;
    return true;
  }
  return false;
}

static void ReportCreationFailure(plume::RenderDevice *device) {
#if defined(EOT_D3D12)
  static bool reported = false;
  if (reported || !device)
    return;
  auto *d3d = static_cast<plume::D3D12Device *>(device)->d3d;
  if (!d3d)
    return;
  const HRESULT reason = d3d->GetDeviceRemovedReason();
  reported = true;
  if (FAILED(reason))
    EOT_ERROR("[gpu] the device was removed: reason {:#010x} (0x887A0005 reset, 0x887A0006 hung, "
              "0x887A0007 internal error, 0x887A0020 driver); every creation fails from here",
              static_cast<u32>(reason));
  else
    EOT_ERROR("[gpu] creation failed with the device alive: memory exhaustion (check commit "
              "charge and event 2004)");
#else
  (void)device;
#endif
}

std::unique_ptr<plume::RenderBuffer>
CreateHostBuffer(plume::RenderDevice *device, const plume::RenderBufferDesc &desc,
                 const char *tag) {
  if (!device)
    return nullptr;
  auto buffer = device->createBuffer(desc);
  if (!buffer
#if defined(EOT_D3D12)
      || static_cast<plume::D3D12Buffer *>(buffer.get())->d3d == nullptr
#else
      || static_cast<plume::VulkanBuffer *>(buffer.get())->vk == VK_NULL_HANDLE
#endif
  ) {
    u32 n;
    if (DiagShouldLog(0x4100 ^ desc.size, &n))
      EOT_ERROR("CreateHostBuffer({}) failed: backend resource null (size={} bytes) x{}",
                tag ? tag : "?", desc.size, n + 1);
    ReportCreationFailure(device);
    return nullptr;
  }
  TagHostAllocation(buffer.get(), tag);
  return buffer;
}

std::unique_ptr<plume::RenderTexture>
CreateHostTexture(plume::RenderDevice *device, const plume::RenderTextureDesc &desc,
                  const char *tag, plume::RenderPool *pool) {
  if (!device)
    return nullptr;
  EOT_CPU_ZONE_DYN(tag ? tag : "host texture");
  state().perf.host_textures++;
  if (tag) {
    if (tag[0] == 's')
      state().perf.host_tex_surface++;
    else if (tag[0] == 'r')
      state().perf.host_tex_mirror++;
    else if (tag[0] == 'g')
      state().perf.host_tex_guest++;
  }
  auto texture = pool ? pool->createTexture(desc) : device->createTexture(desc);
  if (!texture
#if defined(EOT_D3D12)
      || static_cast<plume::D3D12Texture *>(texture.get())->d3d == nullptr
#else
      || static_cast<plume::VulkanTexture *>(texture.get())->vk == VK_NULL_HANDLE
#endif
  ) {
    u32 n;
    if (DiagShouldLog(0x4000 ^ (u64(desc.width) << 16) ^ desc.height ^ (u64(desc.format) << 40), &n))
      EOT_ERROR("CreateHostTexture({}) failed: backend resource null ({}x{} fmt={} flags={:#x}) x{}",
                tag ? tag : "?", desc.width, desc.height, static_cast<u32>(desc.format),
                static_cast<u32>(desc.flags), n + 1);
    ReportCreationFailure(device);
    return nullptr;
  }
  TagHostAllocation(texture.get(), tag, desc);
  return texture;
}

std::unique_ptr<plume::RenderPipeline>
CreateHostGraphicsPipeline(plume::RenderDevice *device,
                           const plume::RenderGraphicsPipelineDesc &desc, const char *tag,
                           bool *skipped) {
  if (skipped)
    *skipped = false;
  if (!device)
    return nullptr;
  plume::RenderGraphicsPipelineDesc traced = desc;
  traced.debugTag = tag ? tag : "?";
  auto pipeline = device->createGraphicsPipeline(traced);
  if (!pipeline
#if defined(EOT_D3D12)
      || static_cast<plume::D3D12GraphicsPipeline *>(pipeline.get())->d3d == nullptr
#else
      || static_cast<plume::VulkanGraphicsPipeline *>(pipeline.get())->vk == VK_NULL_HANDLE
#endif
  ) {
    u32 n;
    if (DiagShouldLog(0x4200, &n))
      EOT_ERROR("CreateHostGraphicsPipeline({}) failed: backend pipeline null x{}",
                tag ? tag : "?", n + 1);
    ReportCreationFailure(device);
    return nullptr;
  }
  return pipeline;
}

bool BuildSwapFramebuffers(VideoState &s) {
  s.swap_framebuffers.clear();
  s.render_semaphores.clear();
  const u32 count = s.swap_chain->getTextureCount();
  s.swap_framebuffers.reserve(count);
  for (u32 i = 0; i < count; ++i) {
    plume::RenderTexture *tex = s.swap_chain->getTexture(i);
    const plume::RenderTexture *color_attachments[1] = {tex};
    plume::RenderFramebufferDesc desc(color_attachments, 1);
    desc.discardInitialColor = true;
    auto fb = s.device->createFramebuffer(desc);
    if (!fb) {
      EOT_ERROR("createFramebuffer failed for back buffer {}", i);
      s.swap_framebuffers.clear();
      return false;
    }
    s.swap_framebuffers.push_back(std::move(fb));
    auto sem = s.device->createCommandSemaphore();
    if (!sem) {
      EOT_ERROR("createCommandSemaphore failed for present semaphore {}", i);
      s.swap_framebuffers.clear();
      return false;
    }
    s.render_semaphores.push_back(std::move(sem));
  }
  return true;
}

#if !defined(EOT_D3D12)
namespace {

constexpr u32 kGuestSsboBindingRange = 4096u;

struct SsboKey {
  VkBuffer b0 = VK_NULL_HANDLE;
  VkBuffer b1 = VK_NULL_HANDLE;
  VkBuffer b2 = VK_NULL_HANDLE;
  bool operator==(const SsboKey &o) const {
    return b0 == o.b0 && b1 == o.b1 && b2 == o.b2;
  }
};
struct SsboKeyHash {
  size_t operator()(const SsboKey &k) const {
    const u64 a = reinterpret_cast<uintptr_t>(k.b0);
    const u64 b = reinterpret_cast<uintptr_t>(k.b1);
    const u64 c = reinterpret_cast<uintptr_t>(k.b2);
    return static_cast<size_t>(a ^ (b * 0x9E3779B97F4A7C15ull) ^ (c * 0xBF58476D1CE4E5B9ull));
  }
};

struct GuestSsboSlotCache {
  VkDescriptorPool pool = VK_NULL_HANDLE;
  std::unordered_map<SsboKey, VkDescriptorSet, SsboKeyHash> sets;
  u32 capacity = 0;
};
GuestSsboSlotCache g_ssbo_cache[kNumFrames];

std::unique_ptr<plume::RenderShader> CreateHostShaderPatched(VideoState &s, const void *data,
                                                             size_t size, const char *entry,
                                                             const char *name) {
  if (!s.device->getCapabilities().descriptorIndexing && data && size) {
    std::vector<u8> patched(static_cast<const u8 *>(data), static_cast<const u8 *>(data) + size);
    if (!PatchSpirvNonBindless(patched, s.bindless_texture_count, s.cube_texture_count,
                              s.bindless_sampler_count)) {
      EOT_ERROR("[gpu] PatchSpirvNonBindless failed for host shader {}", name ? name : "?");
      return nullptr;
    }
    return s.device->createShader(patched.data(), patched.size(), entry, kHostShaderFormat);
  }
  return s.device->createShader(data, size, entry, kHostShaderFormat);
}

} // namespace

void GuestSsboCacheResetSlot(VideoState &s, u32 slot) {
  if (slot >= kNumFrames)
    return;
  auto &c = g_ssbo_cache[slot];
  if (c.pool != VK_NULL_HANDLE && s.device) {
    auto *vk_dev = static_cast<plume::VulkanDevice *>(s.device.get());
    if (vk_dev && vk_dev->vk != VK_NULL_HANDLE)
      vkDestroyDescriptorPool(vk_dev->vk, c.pool, nullptr);
  }
  c.pool = VK_NULL_HANDLE;
  c.sets.clear();
  c.capacity = 0;
  s.bound_ssbo_set = nullptr;
  s.bound_ssbo_offsets[0] = s.bound_ssbo_offsets[1] = s.bound_ssbo_offsets[2] = ~0u;
}

void GuestSsboCacheResetAll(VideoState &s) {
  for (u32 i = 0; i < kNumFrames; ++i)
    GuestSsboCacheResetSlot(s, i);
}

bool BindGuestDynamicSsbo(VideoState &s, plume::RenderCommandList *cmd,
                          const plume::RenderBuffer *b0, u64 o0,
                          const plume::RenderBuffer *b1, u64 o1,
                          const plume::RenderBuffer *b2, u64 o2) {
  if (!cmd || !s.device || !s.pipeline_layout || !b0 || !b1 || !b2)
    return false;
  auto *vk_dev = static_cast<plume::VulkanDevice *>(s.device.get());
  auto *vk_layout = static_cast<plume::VulkanPipelineLayout *>(s.pipeline_layout.get());
  auto *vk_cmd = static_cast<plume::VulkanCommandList *>(cmd);
  if (!vk_dev || !vk_layout || vk_layout->vk == VK_NULL_HANDLE ||
      vk_layout->descriptorSetLayouts.size() < 2)
    return false;
  const u32 slot = s.recording_slot();
  auto &c = g_ssbo_cache[slot];
  const SsboKey key{
      static_cast<const plume::VulkanBuffer *>(b0)->vk,
      static_cast<const plume::VulkanBuffer *>(b1)->vk,
      static_cast<const plume::VulkanBuffer *>(b2)->vk,
  };
  VkDescriptorSet dset = VK_NULL_HANDLE;
  if (auto it = c.sets.find(key); it != c.sets.end()) {
    dset = it->second;
  } else {
    if (c.pool == VK_NULL_HANDLE) {
      constexpr u32 kMaxSetsPerSlot = 64;
      VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, kMaxSetsPerSlot * 3};
      VkDescriptorPoolCreateInfo pci = {};
      pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
      pci.maxSets = kMaxSetsPerSlot;
      pci.poolSizeCount = 1;
      pci.pPoolSizes = &ps;
      if (vkCreateDescriptorPool(vk_dev->vk, &pci, nullptr, &c.pool) != VK_SUCCESS) {
        EOT_ERROR("[gpu] dynamic SSBO vkCreateDescriptorPool failed");
        return false;
      }
      c.capacity = kMaxSetsPerSlot;
    }
    if (c.sets.size() >= c.capacity) {
      EOT_ERROR("[gpu] dynamic SSBO descriptor pool exhausted (slot {} cap {})", slot, c.capacity);
      return false;
    }
    VkDescriptorSetLayout dsl = vk_layout->descriptorSetLayouts[1]->vk;
    VkDescriptorSetAllocateInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorPool = c.pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &dsl;
    if (vkAllocateDescriptorSets(vk_dev->vk, &ai, &dset) != VK_SUCCESS || dset == VK_NULL_HANDLE) {
      EOT_ERROR("[gpu] dynamic SSBO vkAllocateDescriptorSets failed");
      return false;
    }
    VkDescriptorBufferInfo bis[3] = {
        {key.b0, 0, kGuestSsboBindingRange},
        {key.b1, 0, kGuestSsboBindingRange},
        {key.b2, 0, kGuestSsboBindingRange},
    };
    VkWriteDescriptorSet writes[3] = {};
    for (u32 b = 0; b < 3; ++b) {
      writes[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      writes[b].dstSet = dset;
      writes[b].dstBinding = b;
      writes[b].descriptorCount = 1;
      writes[b].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
      writes[b].pBufferInfo = &bis[b];
    }
    vkUpdateDescriptorSets(vk_dev->vk, 3, writes, 0, nullptr);
    c.sets.emplace(key, dset);
  }
  const u32 dyn[3] = {static_cast<u32>(o0), static_cast<u32>(o1), static_cast<u32>(o2)};
  if (s.bound_ssbo_set == dset && s.bound_ssbo_offsets[0] == dyn[0] &&
      s.bound_ssbo_offsets[1] == dyn[1] && s.bound_ssbo_offsets[2] == dyn[2]) {
    return true;
  }
  vkCmdBindDescriptorSets(vk_cmd->vk, VK_PIPELINE_BIND_POINT_GRAPHICS, vk_layout->vk, 1, 1, &dset,
                          3, dyn);
  s.bound_ssbo_set = dset;
  s.bound_ssbo_offsets[0] = dyn[0];
  s.bound_ssbo_offsets[1] = dyn[1];
  s.bound_ssbo_offsets[2] = dyn[2];
  return true;
}
#endif

bool BuildPipelineLayout(VideoState &s) {
  plume::RenderPipelineLayoutBuilder layout_builder;
  layout_builder.begin(false, true);

#if !defined(EOT_D3D12)
  s.use_dynamic_ssbo = UsesDynamicSsboPath(s.device.get());
  if (s.use_dynamic_ssbo) {
    auto *vk_dev = static_cast<plume::VulkanDevice *>(s.device.get());
    const auto &caps = s.device->getCapabilities();
    EOT_INFO("[gpu] using dynamic-SSBO shader path (vendor=0x{:x} stock_adreno={} bda={} int64={} "
             "bindless={})",
             static_cast<u32>(s.device->getDescription().vendor),
             IsStockAdrenoDevice(s.device.get()) ? 1 : 0, caps.bufferDeviceAddress ? 1 : 0,
             caps.shaderInt64 ? 1 : 0, caps.descriptorIndexing ? 1 : 0);
    if (vk_dev && vk_dev->physicalDeviceProperties.limits.maxDescriptorSetStorageBuffersDynamic < 3u) {
      EOT_ERROR("[gpu] device maxDescriptorSetStorageBuffersDynamic={} < 3; dynamic SSBO path may fail",
                vk_dev->physicalDeviceProperties.limits.maxDescriptorSetStorageBuffersDynamic);
    }
  }
#else
  s.use_dynamic_ssbo = false;
#endif
  const auto &caps = s.device->getCapabilities();
  s.ssbo_offset_alignment = std::max<u64>(256u, caps.minStorageBufferOffsetAlignment);

  const u32 device_bindless = caps.maxBindlessTextures;
#if defined(EOT_D3D12)
  const bool split_nonbindless = false;
#else
  const bool split_nonbindless = !caps.descriptorIndexing;
#endif
  const u32 max_tex_cap =
      (caps.descriptorIndexing || !split_nonbindless) ? kBindlessTextureCount : 4096u;
  u32 total_texture_budget = 0;
  if (!split_nonbindless) {
    s.bindless_texture_count =
        device_bindless > 0 ? std::min(device_bindless, max_tex_cap) : max_tex_cap;
    s.cube_texture_count = s.bindless_texture_count;
    if (s.bindless_texture_count < kNullTextureDescriptorCount + 4u) {
      EOT_ERROR("[gpu] device texture descriptor limit too small: {}", s.bindless_texture_count);
      return false;
    }
  } else {
    // On non-bindless drivers, the two image descriptor sets at sets 0 and 2 both count
    // against maxDescriptorSetSampledImages (per set) and maxPerStageDescriptorSampledImages
    // (across sets in the pipeline layout, including the 1-slot dummy set 1 when used).
    u32 per_set_limit = device_bindless;
    u32 per_stage_limit = device_bindless > 0 ? device_bindless * 2u : 4096u;
#if !defined(EOT_D3D12)
    if (auto *vk_dev = static_cast<plume::VulkanDevice *>(s.device.get())) {
      const auto &limits = vk_dev->physicalDeviceProperties.limits;
      if (limits.maxDescriptorSetSampledImages > 0)
        per_set_limit = std::min<u32>(limits.maxDescriptorSetSampledImages, 4096u);
      if (limits.maxPerStageDescriptorSampledImages > 0)
        per_stage_limit = std::min<u32>(limits.maxPerStageDescriptorSampledImages, 4096u);
    }
#endif
    if (per_set_limit == 0 || per_stage_limit == 0) {
      EOT_ERROR("[gpu] device sampled-image limits unavailable (set {}, stage {})",
                per_set_limit, per_stage_limit);
      return false;
    }
    const u32 dummy_images = s.use_dynamic_ssbo ? 0u : 1u;
    const u32 min_per_heap = kNullTextureDescriptorCount + 4u;
    if (per_set_limit < min_per_heap ||
        per_stage_limit < dummy_images + 2u * min_per_heap) {
      EOT_ERROR("[gpu] device sampled-image per-stage budget too small for split heaps: {} "
                "(per-set {}, dummy {})", per_stage_limit, per_set_limit, dummy_images);
      return false;
    }
    const u32 total_cap = std::min<u32>(per_set_limit * 2u, per_stage_limit - dummy_images);
    // Cube maps are rare (sky/reflection probes); cap set 2 at 32 slots (16 on <=256-slot GPUs
    // like Mali-G52) so set 0 keeps as much of the per-stage sampled-image budget as possible.
    const u32 max_cube_cap = total_cap <= 256u ? 16u : 32u;
    u32 cube_slots = std::max<u32>(min_per_heap, std::min<u32>(max_cube_cap, total_cap / 8u));
    cube_slots = std::min<u32>(cube_slots, per_set_limit);
    cube_slots = std::min<u32>(cube_slots, total_cap - min_per_heap);
    if (cube_slots < min_per_heap) {
      EOT_ERROR("[gpu] device cube heap budget too small: {} (per-set {}, per-stage {})",
                cube_slots, per_set_limit, per_stage_limit);
      return false;
    }
    u32 noncube_slots = std::min<u32>(per_set_limit, total_cap - cube_slots);
    if (noncube_slots < min_per_heap) {
      noncube_slots = min_per_heap;
      if (cube_slots + noncube_slots > per_stage_limit - dummy_images) {
        cube_slots = per_stage_limit - dummy_images - noncube_slots;
        if (cube_slots < min_per_heap) {
          EOT_ERROR("[gpu] device texture heaps cannot split within limits: per-set {}, "
                    "per-stage {}, min {}", per_set_limit, per_stage_limit, min_per_heap);
          return false;
        }
      }
    }
    s.cube_texture_count = cube_slots;
    s.bindless_texture_count = noncube_slots;
    total_texture_budget = noncube_slots + cube_slots;
    EOT_INFO("[gpu] non-bindless texture heaps split: set0 non-cube={} set2 cube={} total={} "
             "(per-set {}, per-stage {}, set1_dummy={})",
             s.bindless_texture_count, s.cube_texture_count, total_texture_budget,
             per_set_limit, per_stage_limit, dummy_images);
  }
  if (s.bindless_texture_count < kBindlessTextureCount) {
    EOT_WARN("[gpu] clamping texture heap from {} to {} slots (device limit {}, bindless={})",
             kBindlessTextureCount, s.bindless_texture_count, device_bindless,
             caps.descriptorIndexing ? 1 : 0);
  }
  const u32 device_samplers = caps.maxBindlessSamplers;
  s.bindless_sampler_count =
      device_samplers > 0 ? std::min(device_samplers, kBindlessSamplerCount) : kBindlessSamplerCount;
  if (s.bindless_sampler_count < kReservedSamplerCount) {
    EOT_ERROR("[gpu] device sampler descriptor limit too small: {}", s.bindless_sampler_count);
    return false;
  }

  plume::RenderDescriptorSetBuilder tex_set_builder;
  tex_set_builder.begin();
  tex_set_builder.addTexture(0, s.bindless_texture_count);
  tex_set_builder.end(caps.descriptorIndexing, s.bindless_texture_count);

  s.texture_descriptor_set = tex_set_builder.create(s.device.get());
  if (!s.texture_descriptor_set) {
    EOT_ERROR("createDescriptorSet for the texture heap failed");
    return false;
  }
  plume::RenderDescriptorSetBuilder cube_set_builder;
  if (split_nonbindless) {
    cube_set_builder.begin();
    cube_set_builder.addTexture(0, s.cube_texture_count);
    cube_set_builder.end(false, s.cube_texture_count);
    s.cube_descriptor_set = cube_set_builder.create(s.device.get());
    if (!s.cube_descriptor_set) {
      EOT_ERROR("createDescriptorSet for the cube texture heap failed");
      return false;
    }
  } else {
    s.cube_descriptor_set.reset();
  }
  for (auto &graveyard : s.descriptor_graveyard)
    graveyard.clear();
  s.descriptor_slot_used.assign(s.bindless_texture_count, false);
  s.descriptor_free_list.clear();
  s.overlay_descriptor_free_list.clear();
  s.overlay_descriptor_base = 0;
  s.overlay_descriptor_end = 0;
  s.resolve_descriptor_free_list.clear();
  s.resolve_descriptor_base = 0;
  s.resolve_descriptor_end = 0;
  constexpr u32 kOverlayReserve = 12u;
  const bool reserve_overlay =
      s.bindless_texture_count >= kNullTextureDescriptorCount + kOverlayReserve + 16u;
  u32 guest_slot_start =
      reserve_overlay ? (kNullTextureDescriptorCount + kOverlayReserve) : kNullTextureDescriptorCount;
  if (reserve_overlay) {
    s.overlay_descriptor_base = kNullTextureDescriptorCount;
    s.overlay_descriptor_end = guest_slot_start;
    s.overlay_descriptor_free_list.reserve(kOverlayReserve);
    for (u32 i = s.overlay_descriptor_end; i > s.overlay_descriptor_base; --i) {
      s.overlay_descriptor_free_list.push_back(i - 1);
      s.descriptor_slot_used[i - 1] = true;
    }
  }
  constexpr u32 kResolveReserve = 24u;
  const bool reserve_resolve =
      split_nonbindless && s.bindless_texture_count >= guest_slot_start + kResolveReserve + 64u;
  if (reserve_resolve) {
    s.resolve_descriptor_base = guest_slot_start;
    s.resolve_descriptor_end = guest_slot_start + kResolveReserve;
    guest_slot_start = s.resolve_descriptor_end;
    s.resolve_descriptor_free_list.reserve(kResolveReserve);
    for (u32 i = s.resolve_descriptor_end; i > s.resolve_descriptor_base; --i) {
      s.resolve_descriptor_free_list.push_back(i - 1);
      s.descriptor_slot_used[i - 1] = true;
    }
    EOT_INFO("[gpu] reserved {} non-bindless descriptor slots for render/resolve/depth targets "
             "(slots {}-{})",
             kResolveReserve, s.resolve_descriptor_base, s.resolve_descriptor_end - 1);
  }
  s.descriptor_free_list.reserve(s.bindless_texture_count - guest_slot_start);
  for (u32 i = s.bindless_texture_count; i > guest_slot_start; --i)
    s.descriptor_free_list.push_back(i - 1);
  for (u32 i = 0; i < kNullTextureDescriptorCount; ++i)
    s.descriptor_slot_used[i] = true;
  s.descriptor_active = guest_slot_start;
  s.descriptor_peak = s.descriptor_active;
  s.descriptor_exhausted = 0;
  s.descriptor_recycled = 0;
  if (s.cube_descriptor_set) {
    s.cube_descriptor_slot_used.assign(s.cube_texture_count, false);
    s.cube_descriptor_free_list.clear();
    s.cube_descriptor_free_list.reserve(s.cube_texture_count - kNullTextureDescriptorCount);
    for (u32 i = s.cube_texture_count; i > kNullTextureDescriptorCount; --i)
      s.cube_descriptor_free_list.push_back(i - 1);
    for (u32 i = 0; i < kNullTextureDescriptorCount; ++i)
      s.cube_descriptor_slot_used[i] = true;
    s.cube_descriptor_active = kNullTextureDescriptorCount;
    s.cube_descriptor_peak = s.cube_descriptor_active;
    s.cube_descriptor_exhausted = 0;
    s.cube_descriptor_recycled = 0;
  }
  if (!BuildNullTextureDescriptors(s))
    return false;
  // On non-bindless drivers (e.g. Adreno 618 Vulkan 1.1) fill every unused slot with the null
  // view so no descriptor in the fixed-size array is ever left uninitialized.
  if (split_nonbindless) {
    auto *null2d = s.null_textures[kNullTexture2DDescriptorIndex].get();
    auto *null2d_view = s.null_texture_views[kNullTexture2DDescriptorIndex].get();
    s.texture_descriptor_set->setTexture(kNullTextureCubeDescriptorIndex, null2d,
                                         plume::RenderTextureLayout::SHADER_READ, null2d_view);
    for (u32 i = kNullTextureDescriptorCount; i < s.bindless_texture_count; ++i) {
      s.texture_descriptor_set->setTexture(i, null2d,
                                           plume::RenderTextureLayout::SHADER_READ, null2d_view);
    }
    if (s.cube_descriptor_set) {
      auto *null_cube = s.null_textures[kNullTextureCubeDescriptorIndex].get();
      auto *null_cube_view = s.null_texture_views[kNullTextureCubeDescriptorIndex].get();
      for (u32 i = kNullTextureDescriptorCount; i < s.cube_texture_count; ++i) {
        s.cube_descriptor_set->setTexture(i, null_cube,
                                          plume::RenderTextureLayout::SHADER_READ, null_cube_view);
      }
    }
  }
  // WoS port (fix101): opaque white, sampled in place of a resolve target whose memory a
  // later resolve of another format has since overwritten (see BindTexturesAndSamplers)
  {
    plume::RenderTextureViewDesc white_desc;
    white_desc.format = plume::RenderFormat::R8G8B8A8_UNORM;
    white_desc.mipLevels = 1;
    white_desc.dimension = plume::RenderTextureViewDimension::TEXTURE_2D;
    white_desc.componentMapping = plume::RenderComponentMapping(
        plume::RenderSwizzle::ONE, plume::RenderSwizzle::ONE, plume::RenderSwizzle::ONE,
        plume::RenderSwizzle::ONE);
    s.white_texture_view = s.null_textures[kNullTexture2DDescriptorIndex]->createTextureView(white_desc);
    const u32 slot = s.white_texture_view ? AllocateDescriptorSlot(s) : kInvalidDescriptorIndex;
    if (slot != kInvalidDescriptorIndex) {
      s.texture_descriptor_set->setTexture(slot, s.null_textures[kNullTexture2DDescriptorIndex].get(),
                                           plume::RenderTextureLayout::SHADER_READ,
                                           s.white_texture_view.get());
      s.white_texture_index = slot;
    }
  }

  // Exact 4-set pipeline layout (fits maxBoundDescriptorSets == 4 on Adreno 618 & Mali-G77):
  //   set 0 = texture heap (2D / Cube / 3D / MSAA)
  //   set 1 = 3 read-only dynamic SSBOs on stock Adreno, or 1-slot null dummy texture elsewhere
  //   set 2 = texture heap (Cube descriptors in guest shaders)
  //   set 3 = sampler heap
  // Dead set 4 (never referenced by any Vulkan guest or host shader) has been removed.
  layout_builder.addDescriptorSet(tex_set_builder);

  plume::RenderDescriptorSetBuilder ssbo_set_builder;
  plume::RenderDescriptorSetBuilder dummy_set_builder;
  if (s.use_dynamic_ssbo) {
    ssbo_set_builder.begin();
    ssbo_set_builder.addStorageBufferDynamic(0, 1);
    ssbo_set_builder.addStorageBufferDynamic(1, 1);
    ssbo_set_builder.addStorageBufferDynamic(2, 1);
    ssbo_set_builder.end(false, 0);
    layout_builder.addDescriptorSet(ssbo_set_builder);
  } else {
    dummy_set_builder.begin();
    dummy_set_builder.addTexture(0, 1);
    dummy_set_builder.end(false, 0);
    s.dummy_descriptor_set = dummy_set_builder.create(s.device.get());
    if (!s.dummy_descriptor_set) {
      EOT_ERROR("createDescriptorSet for the dummy set 1 failed");
      return false;
    }
    s.dummy_descriptor_set->setTexture(0, s.null_textures[kNullTexture2DDescriptorIndex].get(),
                                       plume::RenderTextureLayout::SHADER_READ,
                                       s.null_texture_views[kNullTexture2DDescriptorIndex].get());
    layout_builder.addDescriptorSet(dummy_set_builder);
  }

  if (s.cube_descriptor_set)
    layout_builder.addDescriptorSet(cube_set_builder);
  else
    layout_builder.addDescriptorSet(tex_set_builder);

  plume::RenderDescriptorSetBuilder sampler_set_builder;
  sampler_set_builder.begin();
  sampler_set_builder.addSampler(0, s.bindless_sampler_count);
  sampler_set_builder.end(caps.descriptorIndexing, s.bindless_sampler_count);
  s.sampler_descriptor_set = sampler_set_builder.create(s.device.get());
  if (!s.sampler_descriptor_set) {
    EOT_ERROR("createDescriptorSet for the sampler heap failed");
    return false;
  }
  s.sampler_descriptor_used.assign(s.bindless_sampler_count, false);

  plume::RenderSamplerDesc linear;
  linear.minFilter = plume::RenderFilter::LINEAR;
  linear.magFilter = plume::RenderFilter::LINEAR;
  linear.mipmapMode = plume::RenderMipmapMode::LINEAR;
  linear.addressU = plume::RenderTextureAddressMode::CLAMP;
  linear.addressV = plume::RenderTextureAddressMode::CLAMP;
  linear.addressW = plume::RenderTextureAddressMode::CLAMP;
  s.linear_sampler = s.device->createSampler(linear);
  plume::RenderSamplerDesc point = linear;
  point.minFilter = plume::RenderFilter::NEAREST;
  point.magFilter = plume::RenderFilter::NEAREST;
  point.mipmapMode = plume::RenderMipmapMode::NEAREST;
  s.point_sampler = s.device->createSampler(point);
  if (!s.linear_sampler || !s.point_sampler) {
    EOT_ERROR("createSampler for the reserved samplers failed");
    return false;
  }
  s.sampler_descriptor_set->setSampler(kSamplerLinearClamp, s.linear_sampler.get());
  s.sampler_descriptor_set->setSampler(kSamplerPointClamp, s.point_sampler.get());
  if (!caps.descriptorIndexing) {
    for (u32 i = kReservedSamplerCount; i < s.bindless_sampler_count; ++i)
      s.sampler_descriptor_set->setSampler(i, s.linear_sampler.get());
  }
  for (u32 i = 0; i < kReservedSamplerCount; ++i)
    s.sampler_descriptor_used[i] = true;

  layout_builder.addDescriptorSet(sampler_set_builder);

#if defined(EOT_D3D12)
  layout_builder.addRootDescriptor(0, 4, plume::RenderRootDescriptorType::CONSTANT_BUFFER);
  layout_builder.addRootDescriptor(1, 4, plume::RenderRootDescriptorType::CONSTANT_BUFFER);
  layout_builder.addRootDescriptor(2, 4, plume::RenderRootDescriptorType::CONSTANT_BUFFER);
  layout_builder.addPushConstant(3, 4, sizeof(CopyPushConstants),
                                 plume::RenderShaderStageFlag::PIXEL);
  layout_builder.addPushConstant(4, 4, sizeof(u32),
                                 plume::RenderShaderStageFlag::VERTEX |
                                     plume::RenderShaderStageFlag::PIXEL);
#else
  layout_builder.addPushConstant(0, 4, kCopyPushConstantByteOffset + sizeof(CopyPushConstants),
                                 plume::RenderShaderStageFlag::VERTEX |
                                     plume::RenderShaderStageFlag::PIXEL);
#endif

  layout_builder.end();
  s.pipeline_layout = layout_builder.create(s.device.get());
  if (!s.pipeline_layout) {
    EOT_ERROR("createPipelineLayout failed");
    return false;
  }
#if defined(EOT_D3D12)
  {
    const auto *layout = static_cast<const plume::D3D12PipelineLayout *>(s.pipeline_layout.get());
    for (u32 r = 0; r < 3 && r < layout->rootDescriptorRootIndicesAndTypes.size(); ++r) {
      const auto &[index, type] = layout->rootDescriptorRootIndicesAndTypes[r];
      if (type == plume::RenderRootDescriptorType::CONSTANT_BUFFER)
        s.root_cbv_index[r] = index;
    }
  }
#endif
  return true;
}

bool BuildHelperPipelines(VideoState &s) {
#if !defined(EOT_D3D12)
  auto make_shader = [&](const void *data, size_t size, const char *name) {
    return CreateHostShaderPatched(s, data, size, "main", name);
  };
#else
  auto make_shader = [&](const void *data, size_t size, const char *) {
    return s.device->createShader(data, size, "main", kHostShaderFormat);
  };
#endif
  s.copy_vs = make_shader(EOT_SHADER_BLOB(copy_vs), "copy_vs");
#if !defined(EOT_D3D12)
  s.present_vs = make_shader(EOT_SHADER_BLOB(present_vs), "present_vs");
#endif
  s.blit_ps = make_shader(EOT_SHADER_BLOB(blit_ps), "blit_ps");
#if !defined(EOT_D3D12)
  s.blit_fast_ps = make_shader(EOT_SHADER_BLOB(blit_fast_ps), "blit_fast_ps");
#endif
  s.copy_depth_ps = make_shader(EOT_SHADER_BLOB(copy_depth_ps), "copy_depth_ps");
#if !defined(EOT_D3D12)
  s.copy_depth_f24_ps = make_shader(EOT_SHADER_BLOB(copy_depth_f24_ps), "copy_depth_f24_ps");
#endif
  if (!s.copy_vs || !s.blit_ps || !s.copy_depth_ps) {
    EOT_ERROR("createShader for the host helper passes failed (copy_vs={} blit_ps={} copy_depth_ps={} "
              "copy_depth_f24_ps={})",
              s.copy_vs ? 1 : 0, s.blit_ps ? 1 : 0, s.copy_depth_ps ? 1 : 0,
              s.copy_depth_f24_ps ? 1 : 0);
    return false;
  }
  s.resolve_msaa_color_ps[0] = make_shader(EOT_SHADER_BLOB(resolve_msaa_color_2x_ps), "resolve_msaa_color_2x_ps");
  s.resolve_msaa_color_ps[1] = make_shader(EOT_SHADER_BLOB(resolve_msaa_color_4x_ps), "resolve_msaa_color_4x_ps");
  s.resolve_msaa_color_ps[2] = make_shader(EOT_SHADER_BLOB(resolve_msaa_color_8x_ps), "resolve_msaa_color_8x_ps");
  s.resolve_msaa_depth_ps[0] = make_shader(EOT_SHADER_BLOB(resolve_msaa_depth_2x_ps), "resolve_msaa_depth_2x_ps");
  s.resolve_msaa_depth_ps[1] = make_shader(EOT_SHADER_BLOB(resolve_msaa_depth_4x_ps), "resolve_msaa_depth_4x_ps");
  s.resolve_msaa_depth_ps[2] = make_shader(EOT_SHADER_BLOB(resolve_msaa_depth_8x_ps), "resolve_msaa_depth_8x_ps");
  for (u32 i = 0; i < 3; ++i) {
    if (!s.resolve_msaa_color_ps[i] || !s.resolve_msaa_depth_ps[i]) {
      EOT_ERROR("createShader for the multisample resolve passes failed");
      return false;
    }
  }
#if defined(EOT_D3D12)
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
    auto *device = static_cast<plume::D3D12Device *>(s.device.get())->d3d;
    s.stencil_ref_supported =
        SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))) &&
        options.PSSpecifiedStencilRefSupported;
    if (s.stencil_ref_supported) {
      s.derive_depth_stencil_ps[0] = s.device->createShader(EOT_SHADER_BLOB(derive_depth_stencil_2x_ps),
                                                            "main", kHostShaderFormat);
      s.derive_depth_stencil_ps[1] = s.device->createShader(EOT_SHADER_BLOB(derive_depth_stencil_4x_ps),
                                                            "main", kHostShaderFormat);
      s.derive_depth_stencil_ps[2] = s.device->createShader(EOT_SHADER_BLOB(derive_depth_stencil_8x_ps),
                                                            "main", kHostShaderFormat);
      for (u32 i = 0; i < 3; ++i)
        s.stencil_ref_supported = s.stencil_ref_supported && s.derive_depth_stencil_ps[i] != nullptr;
    }
    EOT_INFO("[gpu] pixel shader stencil reference: {}", s.stencil_ref_supported ? "supported" : "not supported");
  }
#endif
  const auto swap_fmt =
      s.swap_chain ? s.swap_chain->getFormat() : plume::RenderFormat::B8G8R8A8_UNORM;
  if (s.blit_fast_ps)
    (void)GetFastBlitPipeline(s, swap_fmt);
  return GetBlitPipeline(s, swap_fmt) != nullptr;
}

plume::RenderPipeline *GetDeriveDepthStencilPipeline(VideoState &s, plume::RenderFormat ds_format,
                                                     u32 src_samples) {
  const int tier = src_samples == 2 ? 0 : src_samples == 4 ? 1 : src_samples == 8 ? 2 : -1;
  if (tier < 0 || !s.stencil_ref_supported || !s.derive_depth_stencil_ps[tier])
    return nullptr;
  const u64 key = (static_cast<u64>(ds_format) << 8) | static_cast<u64>(tier);
  auto it = s.derive_depth_stencil_pipelines.find(key);
  if (it != s.derive_depth_stencil_pipelines.end())
    return it->second.get();
  plume::RenderGraphicsPipelineDesc desc;
  desc.pipelineLayout = s.pipeline_layout.get();
  desc.vertexShader = s.copy_vs.get();
  desc.pixelShader = s.derive_depth_stencil_ps[tier].get();
  desc.primitiveTopology = plume::RenderPrimitiveTopology::TRIANGLE_LIST;
  desc.cullMode = plume::RenderCullMode::NONE;
  desc.depthFunction = plume::RenderComparisonFunction::ALWAYS;
  desc.depthEnabled = true;
  desc.depthWriteEnabled = true;
  desc.stencilEnabled = true;
  desc.stencilReadMask = 0xFF;
  desc.stencilWriteMask = 0xFF;
  desc.stencilReference = 0;
  desc.stencilFrontFace.compareFunction = plume::RenderComparisonFunction::ALWAYS;
  desc.stencilFrontFace.passOp = plume::RenderStencilOp::REPLACE;
  desc.stencilFrontFace.failOp = plume::RenderStencilOp::REPLACE;
  desc.stencilFrontFace.depthFailOp = plume::RenderStencilOp::REPLACE;
  desc.stencilBackFace = desc.stencilFrontFace;
  desc.renderTargetCount = 0;
  desc.depthTargetFormat = ds_format;
  auto pso = CreateHostGraphicsPipeline(s.device.get(), desc, "derive-depth-stencil");
  if (!pso)
    return nullptr;
  auto *raw = pso.get();
  s.derive_depth_stencil_pipelines.emplace(key, std::move(pso));
  return raw;
}

plume::RenderPipeline *GetResolveMsaaPipeline(VideoState &s, plume::RenderFormat dst_format,
                                              u32 src_samples, bool depth) {
  const int tier = src_samples == 2 ? 0 : src_samples == 4 ? 1 : src_samples == 8 ? 2 : -1;
  if (tier < 0)
    return nullptr;
  const u64 key = (static_cast<u64>(dst_format) << 8) | (static_cast<u64>(tier) << 1) |
                  (depth ? 1u : 0u);
  auto it = s.resolve_msaa_pipelines.find(key);
  if (it != s.resolve_msaa_pipelines.end())
    return it->second.get();
  plume::RenderGraphicsPipelineDesc desc;
  desc.pipelineLayout = s.pipeline_layout.get();
  desc.vertexShader = s.copy_vs.get();
  desc.primitiveTopology = plume::RenderPrimitiveTopology::TRIANGLE_LIST;
  desc.cullMode = plume::RenderCullMode::NONE;
  desc.depthFunction = plume::RenderComparisonFunction::ALWAYS;
  if (depth) {
    desc.pixelShader = s.resolve_msaa_depth_ps[tier].get();
    desc.depthEnabled = true;
    desc.depthWriteEnabled = true;
    desc.renderTargetCount = 0;
    desc.depthTargetFormat = dst_format;
  } else {
    desc.pixelShader = s.resolve_msaa_color_ps[tier].get();
    desc.depthEnabled = false;
    desc.depthWriteEnabled = false;
    desc.renderTargetCount = 1;
    desc.renderTargetFormat[0] = dst_format;
    desc.renderTargetBlend[0] = plume::RenderBlendDesc::Copy();
    desc.depthTargetFormat = plume::RenderFormat::UNKNOWN;
  }
  auto pso = CreateHostGraphicsPipeline(s.device.get(), desc, "resolve-msaa");
  if (!pso)
    return nullptr;
  auto *raw = pso.get();
  s.resolve_msaa_pipelines.emplace(key, std::move(pso));
  return raw;
}

plume::RenderPipeline *GetBlitPipeline(VideoState &s, plume::RenderFormat rt_format, u32 samples) {
  samples = std::max(samples, 1u);
  const u64 key = static_cast<u64>(rt_format) | (static_cast<u64>(samples) << 32);
  auto it = s.blit_pipelines.find(key);
  if (it != s.blit_pipelines.end())
    return it->second.get();
  plume::RenderGraphicsPipelineDesc desc;
  desc.pipelineLayout = s.pipeline_layout.get();
  desc.vertexShader = s.copy_vs.get();
  desc.pixelShader = s.blit_ps.get();
  desc.depthFunction = plume::RenderComparisonFunction::ALWAYS;
  desc.depthEnabled = false;
  desc.depthWriteEnabled = false;
  desc.primitiveTopology = plume::RenderPrimitiveTopology::TRIANGLE_LIST;
  desc.cullMode = plume::RenderCullMode::NONE;
  desc.renderTargetCount = 1;
  desc.renderTargetFormat[0] = rt_format;
  desc.renderTargetBlend[0] = plume::RenderBlendDesc::Copy();
  desc.depthTargetFormat = plume::RenderFormat::UNKNOWN;
  desc.multisampling.sampleCount = static_cast<plume::RenderSampleCounts>(samples);
  auto pso = CreateHostGraphicsPipeline(s.device.get(), desc, samples > 1 ? "blit-broadcast" : "blit");
  if (!pso) {
    EOT_ERROR("[gpu] blit pipeline creation failed (rt_format={} samples={})",
              static_cast<u32>(rt_format), samples);
    return nullptr;
  }
  auto *raw = pso.get();
  s.blit_pipelines.emplace(key, std::move(pso));
  return raw;
}

plume::RenderPipeline *GetFastBlitPipeline(VideoState &s, plume::RenderFormat rt_format,
                                           u32 samples) {
  if (!s.blit_fast_ps)
    return GetBlitPipeline(s, rt_format, samples);
  samples = std::max(samples, 1u);
  const u64 key = static_cast<u64>(rt_format) | (static_cast<u64>(samples) << 32);
  auto it = s.blit_fast_pipelines.find(key);
  if (it != s.blit_fast_pipelines.end())
    return it->second.get();
  plume::RenderGraphicsPipelineDesc desc;
  desc.pipelineLayout = s.pipeline_layout.get();
  desc.vertexShader = s.copy_vs.get();
  desc.pixelShader = s.blit_fast_ps.get();
  desc.depthFunction = plume::RenderComparisonFunction::ALWAYS;
  desc.depthEnabled = false;
  desc.depthWriteEnabled = false;
  desc.primitiveTopology = plume::RenderPrimitiveTopology::TRIANGLE_LIST;
  desc.cullMode = plume::RenderCullMode::NONE;
  desc.renderTargetCount = 1;
  desc.renderTargetFormat[0] = rt_format;
  desc.renderTargetBlend[0] = plume::RenderBlendDesc::Copy();
  desc.depthTargetFormat = plume::RenderFormat::UNKNOWN;
  desc.multisampling.sampleCount = static_cast<plume::RenderSampleCounts>(samples);
  auto pso = CreateHostGraphicsPipeline(s.device.get(), desc,
                                        samples > 1 ? "blit-fast-broadcast" : "blit-fast");
  if (!pso)
    return GetBlitPipeline(s, rt_format, samples);
  auto *raw = pso.get();
  s.blit_fast_pipelines.emplace(key, std::move(pso));
  return raw;
}

SwapchainRotation CurrentSwapchainRotation(const VideoState &s) noexcept {
#if defined(EOT_D3D12)
  (void)s;
  return SwapchainRotation::Identity;
#else
  if (!s.swap_chain)
    return SwapchainRotation::Identity;
  const auto *vk_sc = static_cast<const plume::VulkanSwapChain *>(s.swap_chain.get());
  return VkTransformToRotation(static_cast<u32>(vk_sc->currentPreTransform));
#endif
}

plume::RenderPipeline *GetPresentPipeline(VideoState &s, plume::RenderFormat rt_format, bool fast) {
#if defined(EOT_D3D12)
  return fast ? GetFastBlitPipeline(s, rt_format) : GetBlitPipeline(s, rt_format);
#else
  if (!s.present_vs)
    return fast ? GetFastBlitPipeline(s, rt_format) : GetBlitPipeline(s, rt_format);
  auto &table = (fast && s.blit_fast_ps) ? s.present_fast_pipelines : s.present_pipelines;
  const u64 key = static_cast<u64>(rt_format);
  auto it = table.find(key);
  if (it != table.end())
    return it->second.get();
  plume::RenderGraphicsPipelineDesc desc;
  desc.pipelineLayout = s.pipeline_layout.get();
  desc.vertexShader = s.present_vs.get();
  desc.pixelShader = (fast && s.blit_fast_ps) ? s.blit_fast_ps.get() : s.blit_ps.get();
  desc.depthFunction = plume::RenderComparisonFunction::ALWAYS;
  desc.depthEnabled = false;
  desc.depthWriteEnabled = false;
  desc.primitiveTopology = plume::RenderPrimitiveTopology::TRIANGLE_LIST;
  desc.cullMode = plume::RenderCullMode::NONE;
  desc.renderTargetCount = 1;
  desc.renderTargetFormat[0] = rt_format;
  desc.renderTargetBlend[0] = plume::RenderBlendDesc::Copy();
  desc.depthTargetFormat = plume::RenderFormat::UNKNOWN;
  desc.multisampling.sampleCount = static_cast<plume::RenderSampleCounts>(1);
  auto pso = CreateHostGraphicsPipeline(s.device.get(), desc, fast ? "present-fast" : "present");
  if (!pso)
    return fast ? GetFastBlitPipeline(s, rt_format) : GetBlitPipeline(s, rt_format);
  auto *raw = pso.get();
  table.emplace(key, std::move(pso));
  return raw;
#endif
}

plume::RenderPipeline *GetDepthCopyPipeline(VideoState &s, plume::RenderFormat ds_format,
                                            u32 samples, bool float24) {
  samples = std::max(samples, 1u);
  if (!s.copy_depth_f24_ps)
    float24 = false;
  const u64 key = static_cast<u64>(ds_format) | (static_cast<u64>(samples) << 32) |
                  (float24 ? 1ull << 63 : 0ull);
  auto it = s.depth_copy_pipelines.find(key);
  if (it != s.depth_copy_pipelines.end())
    return it->second.get();
  plume::RenderGraphicsPipelineDesc desc;
  desc.pipelineLayout = s.pipeline_layout.get();
  desc.vertexShader = s.copy_vs.get();
  desc.pixelShader = float24 ? s.copy_depth_f24_ps.get() : s.copy_depth_ps.get();
  desc.depthFunction = plume::RenderComparisonFunction::ALWAYS;
  desc.depthEnabled = true;
  desc.depthWriteEnabled = true;
  desc.primitiveTopology = plume::RenderPrimitiveTopology::TRIANGLE_LIST;
  desc.cullMode = plume::RenderCullMode::NONE;
  desc.renderTargetCount = 0;
  desc.depthTargetFormat = ds_format;
  desc.multisampling.sampleCount = static_cast<plume::RenderSampleCounts>(samples);
  auto pso = CreateHostGraphicsPipeline(s.device.get(), desc,
                                        samples > 1 ? "copy-depth-broadcast" : "copy-depth");
  if (!pso)
    return nullptr;
  auto *raw = pso.get();
  s.depth_copy_pipelines.emplace(key, std::move(pso));
  return raw;
}

namespace {

std::string PanelMode() {
#if defined(__PROSPERO__)
  // One display, its mode chosen by plume when it made the swap chain
  if (const auto &chain = state().swap_chain)
    return std::format("{}x{} PS5 display", chain->getWidth(), chain->getHeight());
  return "PS5 display";
#elif defined(__ANDROID__)
  if (const auto &chain = state().swap_chain)
    return std::format("{}x{} Android Vulkan", chain->getWidth(), chain->getHeight());
  return "Android Vulkan";
#else
  int count = 0;
  SDL_Window **windows = SDL_GetWindows(&count);
  SDL_Window *win = (windows && count > 0) ? windows[0] : nullptr;
  SDL_free(windows);
  if (!win)
    return "unknown";
  const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(win));
  if (!mode)
    return "unknown";
  return std::format("{}x{} @ {:.0f} Hz", mode->w, mode->h, mode->refresh_rate);
#endif
}

}

namespace {

// Keeps the guest's video mode when exclusive fullscreen sets the resolution cvar.
void PinGuestVideoMode() {
  for (auto &entry : rex::cvar::GetRegistry())
    if ((entry.name == "video_mode_width" || entry.name == "video_mode_height") && entry.default_value != "0")
      entry.default_value = "0";
}

}

bool Video::CreateHostDevice(rex::ui::Window *window) {
  if (!window) {
    EOT_ERROR("Video::CreateHostDevice: null window");
    return false;
  }
  auto &s = state();
  std::lock_guard lock(s.mutex);
  if (s.ready)
    return true;
  s.gameplay_active.store(false, std::memory_order_release);
  RenderDocInit();

  plume::RenderWindow render_window{};
#if defined(_WIN32)
  render_window = static_cast<plume::RenderWindow>(window->GetNativeWindowHandle());
  if (!render_window) {
    EOT_ERROR("Window has no native HWND yet");
    return false;
  }
#elif defined(__PROSPERO__)
  // The display: plume makes its surface with VK_KHR_display at this size
  // (ps5/patches/plume-ps5.patch)
  render_window = {window->GetActualPhysicalWidth(), window->GetActualPhysicalHeight()};
#elif defined(PLUME_SDL_VULKAN_ENABLED)
  {
    int count = 0;
    SDL_Window **windows = SDL_GetWindows(&count);
    render_window = (windows && count > 0) ? windows[0] : nullptr;
    SDL_free(windows);
  }
  if (!render_window) {
    EOT_ERROR("No SDL window exists yet");
    return false;
  }
#elif defined(__ANDROID__)
  render_window = static_cast<plume::RenderWindow>(window->GetNativeWindowHandle());
  if (!render_window) {
    EOT_ERROR("Window has no native ANativeWindow yet");
    return false;
  }
#elif defined(__APPLE__)
  if (!eot::platform::PrepareMoltenVK() || !eot::platform::GetMetalRenderWindow(render_window))
    return false;
#else
  EOT_ERROR("Native window handles are not wired up for this platform");
  return false;
#endif
  s.native_window = render_window;

#if defined(EOT_D3D12)
#if defined(EOT_D3D12)
  if (Settings::D3D12Debug()) {
    ID3D12Debug *debug = nullptr;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) {
      debug->EnableDebugLayer();
      debug->Release();
      EOT_INFO("[gpu] D3D12 debug layer enabled (eot_d3d12_debug)");
    }
  }
#endif
  s.render_iface = plume::CreateD3D12Interface();
#else
  plume::setVulkanLogCallback(&PlumeLogToRex);
  s.render_iface = plume::CreateVulkanInterface();
#endif
  if (!s.render_iface) {
    EOT_ERROR("plume CreateInterface failed");
    return false;
  }
  s.device = s.render_iface->createDevice();
  if (!s.device) {
    EOT_ERROR("plume createDevice failed");
    return false;
  }
#if !defined(EOT_D3D12)
  {
    auto *vk_dev = static_cast<plume::VulkanDevice *>(s.device.get());
    bool hdr_r11g11b10_ok = false;
    bool shadow_d32_ok = false;
    bool depth_d24s8_ok = false;
    bool lazy_mem_ok = false;
    if (vk_dev && vk_dev->physicalDevice != VK_NULL_HANDLE) {
      const bool is_adreno = vk_dev->physicalDeviceProperties.vendorID == 0x5143;
      const bool stock_adreno = IsStockAdrenoDevice(s.device.get());
      VkFormatProperties fp{};
      vkGetPhysicalDeviceFormatProperties(vk_dev->physicalDevice,
                                          VK_FORMAT_B10G11R11_UFLOAT_PACK32, &fp);
      const VkFormatFeatureFlags want_hdr =
          VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
          VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
          VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
          VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
          VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
          VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
      hdr_r11g11b10_ok = (fp.optimalTilingFeatures & want_hdr) == want_hdr;

      fp = {};
      vkGetPhysicalDeviceFormatProperties(vk_dev->physicalDevice, VK_FORMAT_D32_SFLOAT, &fp);
      const VkFormatFeatureFlags want_depth =
          VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
          VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
          VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
          VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
      shadow_d32_ok = (fp.optimalTilingFeatures & want_depth) == want_depth;

      fp = {};
      vkGetPhysicalDeviceFormatProperties(vk_dev->physicalDevice, VK_FORMAT_D24_UNORM_S8_UINT, &fp);
      depth_d24s8_ok = (fp.optimalTilingFeatures & want_depth) == want_depth;

      VkPhysicalDeviceMemoryProperties mp{};
      vkGetPhysicalDeviceMemoryProperties(vk_dev->physicalDevice, &mp);
      for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) {
          lazy_mem_ok = true;
          break;
        }
      }
      bool vrs_ok = false;
      {
        uint32_t ext_count = 0;
        if (vkEnumerateDeviceExtensionProperties(vk_dev->physicalDevice, nullptr, &ext_count,
                                                 nullptr) == VK_SUCCESS && ext_count > 0) {
          std::vector<VkExtensionProperties> exts(ext_count);
          if (vkEnumerateDeviceExtensionProperties(vk_dev->physicalDevice, nullptr, &ext_count,
                                                   exts.data()) == VK_SUCCESS) {
            for (const auto &e : exts) {
              if (std::strcmp(e.extensionName, "VK_KHR_fragment_shading_rate") == 0) {
                vrs_ok = true;
                break;
              }
            }
          }
        }
      }
      SetHardwareFormatCaps(hdr_r11g11b10_ok, shadow_d32_ok);
      if (IsAffectedStockAdreno618CrashDriver(s.device.get())) {
        EOT_INFO("[gpu] stock Adreno 618 crash driver (vendor {:#06x}): load_store_none=0 "
                 "(explicit depth LOAD/STORE workaround)",
                 vk_dev->physicalDeviceProperties.vendorID);
      } else if (stock_adreno) {
        EOT_INFO("[gpu] stock Adreno (vendor {:#06x}): keeping mobile capabilities "
                 "(lazy_mem={} load_store_none={})",
                 vk_dev->physicalDeviceProperties.vendorID, lazy_mem_ok ? 1 : 0,
                 vk_dev->loadStoreOpNoneSupported ? 1 : 0);
      } else if (is_adreno) {
        EOT_INFO("[gpu] custom Adreno driver active (vendor {:#06x}): keeping mobile capabilities "
                 "(lazy_mem={} load_store_none={})",
                 vk_dev->physicalDeviceProperties.vendorID, lazy_mem_ok ? 1 : 0,
                 vk_dev->loadStoreOpNoneSupported ? 1 : 0);
      }
      EOT_INFO("[gpu] mobile caps: r11g11b10={} (on={}) shadow_d32={} (on={}) d24s8={} lazy_mem={} "
               "load_store_none={} uma={} vrs={} (pipe={} mode={})",
               hdr_r11g11b10_ok ? 1 : 0, HdrR11G11B10Enabled() ? 1 : 0, shadow_d32_ok ? 1 : 0,
               ShadowD32Enabled() ? 1 : 0, depth_d24s8_ok ? 1 : 0, lazy_mem_ok ? 1 : 0,
               vk_dev->loadStoreOpNoneSupported ? 1 : 0,
               vk_dev->capabilities.uma ? 1 : 0, vrs_ok ? 1 : 0,
               vk_dev->fragmentShadingRateSupported ? 1 : 0, Settings::VrsMode());
      if (Settings::Msaa() > 1 || Settings::ShadowMapSize() > 2048 ||
          (hdr_r11g11b10_ok && !HdrR11G11B10Enabled())) {
        EOT_WARN("[gpu] heavy mobile config active: msaa={} shadow_map_size={} hdr_r11g11b10={} "
                 "(select FAST/CONSOLE/HIGH preset to reset for locked 60 FPS)",
                 Settings::Msaa(), Settings::ShadowMapSize(), HdrR11G11B10Enabled() ? 1 : 0);
      }
      // WoS port: include every active capability / effective pipeline-affecting setting in
      // the v4 VkPipelineCache key. Bumping the cache version and keying by these states makes
      // a poisoned cross-build/driver blob (the stock Adreno 735 v3 cache) unreachable while
      // custom drivers keep their own keyed caches.
      u64 caps_key = 1469598103934665603ull;
      auto mix_key = [&caps_key](u64 v) {
        caps_key ^= v;
        caps_key *= 1099511628211ull;
      };
      mix_key(vk_dev->loadStoreOpNoneSupported ? 1u : 0u);
      mix_key(vk_dev->fragmentShadingRateSupported ? 1u : 0u);
      mix_key(vrs_ok ? 1u : 0u);
      mix_key(vk_dev->capabilities.uma ? 1u : 0u);
      mix_key(lazy_mem_ok ? 1u : 0u);
      mix_key(hdr_r11g11b10_ok ? 1u : 0u);
      mix_key(HdrR11G11B10Enabled() ? 1u : 0u);
      mix_key(shadow_d32_ok ? 1u : 0u);
      mix_key(ShadowD32Enabled() ? 1u : 0u);
      mix_key(depth_d24s8_ok ? 1u : 0u);
      mix_key(static_cast<u64>(static_cast<u32>(Settings::VrsMode())));
      const i32 asked_msaa = Settings::Msaa();
      u32 effective_msaa = (asked_msaa == 2 || asked_msaa == 4 || asked_msaa == 8)
                               ? static_cast<u32>(asked_msaa)
                               : 1u;
      if (effective_msaa > 1 && IsAdreno6xxDevice(s.device.get()) &&
          InternalRenderWidth() >= 1920u) {
        effective_msaa = 1u;
      } else if (effective_msaa > 2 &&
                 s.device->getDescription().name.find("Mali-") != std::string::npos &&
                 InternalRenderWidth() >= 1920u) {
        effective_msaa = 2u;
      }
      if (effective_msaa > 1) {
        const plume::RenderFormat formats[] = {
            plume::RenderFormat::R16G16B16A16_FLOAT, plume::RenderFormat::R8G8B8A8_UNORM,
            plume::RenderFormat::R16G16B16A16_UNORM, DepthRenderTargetFormat()};
        plume::RenderSampleCounts mask = ~0u;
        for (const plume::RenderFormat f : formats)
          mask &= s.device->getSampleCountsSupported(f);
        while (effective_msaa > 1 && !(mask & effective_msaa))
          effective_msaa >>= 1;
      }
      mix_key(effective_msaa);
      const std::string preset = rex::cvar::GetFlagByName("eot_quality_preset");
      for (const char ch : preset)
        mix_key(static_cast<u8>(ch));
      mix_key(0xFFu);
      s.pipeline_cache_caps_key = caps_key;
      EOT_INFO("[gpu] pipeline cache caps key {:#018x} (msaa={} load_store_none={} vrs={}/{} "
               "preset={})",
               caps_key, effective_msaa, vk_dev->loadStoreOpNoneSupported ? 1 : 0,
               Settings::VrsMode(), vk_dev->fragmentShadingRateSupported ? 1 : 0, preset);
    }
  }
#endif


  {
    std::filesystem::path root;
    if (auto *rt = rex::Runtime::instance())
      root = rt->cache_root();
    if (root.empty())
      root = rex::filesystem::GetUserFolder() / "renderer";
    // WoS port: key the Vulkan pipeline cache by physical device + driver version (and optional
    // custom driver id) so Adreno/Mali/driver updates and Turnip never read incompatible blobs.
    // Remove the old unkeyed files once; they were built by arbitrary drivers.
    std::error_code rm_ec;
    std::filesystem::remove(root / "pso" / "plume_vk_pipeline_cache.bin", rm_ec);
    std::filesystem::remove(root / "pso" / "plume_vk_pipeline_cache_v2.bin", rm_ec);
    u32 cache_vendor = 0, cache_device = 0, cache_driver = 0;
    const std::string vk_cache_path =
        VulkanPipelineCachePath(s, root, &cache_vendor, &cache_device, &cache_driver);
    if (s.device->loadPipelineCache(vk_cache_path)) {
      s.pipeline_cache_warm.store(true, std::memory_order_release);
      std::error_code ec;
      const auto bytes = std::filesystem::file_size(vk_cache_path, ec);
      EOT_INFO("[pso] loaded Vulkan VkPipelineCache ({} bytes) from {} (vendor={:#06x} "
               "device={:#06x} driver={:#010x} custom={} caps={:#018x})",
               ec ? 0ull : bytes, vk_cache_path, cache_vendor, cache_device, cache_driver,
               CustomGpuDriverId().empty() ? "<system>" : CustomGpuDriverId(),
               s.pipeline_cache_caps_key);
    } else {
      EOT_INFO("[pso] starting fresh Vulkan VkPipelineCache ({}) (vendor={:#06x} device={:#06x} "
               "driver={:#010x} custom={} caps={:#018x})",
               vk_cache_path, cache_vendor, cache_device, cache_driver,
               CustomGpuDriverId().empty() ? "<system>" : CustomGpuDriverId(),
               s.pipeline_cache_caps_key);
    }
  }
  s.backend_info = DescribeBackend(s.device.get());
  ApplyAdreno6xxAutoProfile(s);

  s.queue = s.device->createCommandQueue(plume::RenderCommandListType::DIRECT);
  for (u32 i = 0; i < kNumFrames; ++i) {
    s.command_lists[i] = s.queue->createCommandList();
    s.fences[i] = s.device->createCommandFence();
    s.acquire_semaphores[i] = s.device->createCommandSemaphore();
  }
  s.command_list = s.command_lists[0].get();

  constexpr uint32_t kMaxFrameLatency = 2;
  {
    const eot::platform::Display display = eot::platform::DisplayFor(window->GetNativeWindowHandle());
    SetAutoRenderHeight(eot::platform::AutoRenderHeight(display));
    SetDisplayHeight(display.height);
    if (display.refresh_hz)
      s.display_refresh_hz = display.refresh_hz;
    EOT_INFO("[gpu] display {}x{} at {} Hz, {} (the display suggests {}p)", display.width, display.height,
             display.refresh_hz, Settings::Fullscreen() ? "fullscreen" : "windowed",
             eot::platform::AutoRenderHeight(display));
    if (Settings::Fullscreen() && Settings::FullscreenMode() == "exclusive") {
      const u32 want_h = InternalRenderHeight();
      const u32 want_w = display.width && display.height
                             ? static_cast<u32>(std::lround(static_cast<f64>(want_h) * display.width /
                                                            display.height))
                             : InternalRenderWidth();
      PinGuestVideoMode();
      rex::cvar::SetFlagByName("resolution", std::format("{}x{}", want_w, want_h));
      rex::cvar::SetFlagByName("fullscreen_exclusive", "true");
      EOT_INFO("[gpu] exclusive fullscreen at the display mode nearest {}x{} for the {}x{} internal render",
               want_w, want_h, InternalRenderWidth(), want_h);
    } else if (rex::cvar::GetFlagByName("fullscreen_exclusive") == "true" ||
               !rex::cvar::GetFlagByName("resolution").empty()) {
      rex::cvar::SetFlagByName("fullscreen_exclusive", "false");
      rex::cvar::SetFlagByName("resolution", "");
    }
  }
  s.present_wait = s.device->getCapabilities().presentWait;
  if (!s.present_wait)
    EOT_INFO("[gpu] no present wait on this driver; the frame's fence paces the presents");
  const uint32_t swap_image_count = Settings::FrameGenEnabled() ? 4u : (kNumFrames + 1);
  EOT_INFO("[gpu] creating swapchain (images={} vsync={} fg={})", swap_image_count,
           Settings::Vsync() ? 1 : 0, Settings::FrameGenEnabled() ? 1 : 0);
  plume::RenderSwapChainDesc desc(render_window, plume::RenderFormat::B8G8R8A8_UNORM, swap_image_count,
                                  s.present_wait, kMaxFrameLatency);
  s.swap_chain = s.queue->createSwapChain(desc);
  if (s.swap_chain) {
#if !defined(EOT_D3D12)
    if (Settings::FrameGenEnabled())
      static_cast<plume::VulkanSwapChain *>(s.swap_chain.get())->setForceFifoPresentMode(true);
#endif
    s.swap_chain->setVsyncEnabled(Settings::Vsync());
#if !defined(EOT_D3D12)
    s.swap_chain->resize();
#endif
  }
  if (!s.swap_chain || s.swap_chain->isEmpty()) {
    EOT_ERROR("plume createSwapChain failed");
    return false;
  }
  if (!BuildSwapFramebuffers(s) || !BuildPipelineLayout(s) || !BuildHelperPipelines(s))
    return false;
  if (!UploadRingInit()) {
    EOT_ERROR("upload ring init failed");
    return false;
  }

#if EOT_GPU_PROFILING
  InitGPUProfiler(static_cast<plume::D3D12Device *>(s.device.get())->d3d,
                  static_cast<plume::D3D12CommandQueue *>(s.queue.get())->d3d);
#endif
  ApplyQualityPresetAtBoot();
  {
    const i32 asked = Settings::Msaa();
    u32 samples = asked == 2 || asked == 4 || asked == 8 ? static_cast<u32>(asked) : 1u;
    if (samples > 1 && IsAdreno6xxDevice(s.device.get()) && InternalRenderWidth() >= 1920u) {
      EOT_WARN("[gpu] Adreno 6xx guardrail: clamping wos_msaa {} -> 1x at {}x{} internal "
               "resolution to avoid GMEM overload",
               asked, InternalRenderWidth(), InternalRenderHeight());
      samples = 1u;
    } else if (samples > 2 &&
               s.device->getDescription().name.find("Mali-") != std::string::npos &&
               InternalRenderWidth() >= 1920u) {
      EOT_WARN("[gpu] Mali mobile guardrail: clamping wos_msaa {} -> 2x at {}x{} internal "
               "resolution to avoid tile-resolve overload",
               asked, InternalRenderWidth(), InternalRenderHeight());
      samples = 2u;
    }
    if (samples > 1) {
      const plume::RenderFormat formats[] = {
          plume::RenderFormat::R16G16B16A16_FLOAT, plume::RenderFormat::R8G8B8A8_UNORM,
          plume::RenderFormat::R16G16B16A16_UNORM, DepthRenderTargetFormat()};
      plume::RenderSampleCounts mask = ~0u;
      for (const plume::RenderFormat f : formats)
        mask &= s.device->getSampleCountsSupported(f);
      while (samples > 1 && !(mask & samples))
        samples >>= 1;
      if (samples != static_cast<u32>(asked))
        EOT_WARN("[gpu] wos_msaa {} is not supported for every scene format (mask {:#x}); using {}x",
                 asked, mask, samples);
    }
    s.host_msaa_samples = samples;
  }
#if defined(EOT_D3D12)
  if (auto *d3d_device = static_cast<plume::D3D12Device *>(s.device.get());
      d3d_device->allocator &&
      d3d_device->allocator->GetD3D12Options().ResourceHeapTier >= D3D12_RESOURCE_HEAP_TIER_2) {
    plume::RenderPoolDesc pool_desc;
    pool_desc.heapType = plume::RenderHeapType::DEFAULT;
    auto pool = s.device->createPool(pool_desc);
    if (pool && static_cast<plume::D3D12Pool *>(pool.get())->d3d)
      s.transient_mirror_pool = std::move(pool);
    else
      EOT_WARN("[gpu] no allocator pool for the picture-in-picture mirrors; they share the heaps");
  }
#endif
  s.ready = true;
  RenderThreadStart();
  EOT_INFO("[gpu] {} on {} ready: swapchain {}x{}, {} bindless texture slots, msaa {}x on the "
           "full-frame surfaces (bc={} astc={} etc2={})",
           s.backend_info, s.device->getDescription().name, s.swap_chain->getWidth(),
           s.swap_chain->getHeight(), s.bindless_texture_count, s.host_msaa_samples,
           s.device->getCapabilities().bcCompression ? 1 : 0,
           s.device->getCapabilities().astcCompression ? 1 : 0,
           s.device->getCapabilities().etc2Compression ? 1 : 0);
  EOT_INFO("[gpu] internal render {}x{} ({} = {:.3f}x the guest's {}x{}), fitted to the window at "
           "present; vsync {}, fps cap {}",
           InternalRenderWidth(), InternalRenderHeight(), Settings::Resolution(),
           RenderScaleFactor(), kGuestRenderWidth, kGuestRenderHeight,
           Settings::Vsync() ? "on" : "off",
           Settings::FpsLimit() > 0 ? std::to_string(Settings::FpsLimit()) : std::string("none"));
#if defined(EOT_D3D12)
  EOT_INFO("[gpu] swap chain: {} buffers, {} frames in flight, tearing {}; panel {}", kNumFrames + 1,
           kMaxFrameLatency,
           static_cast<plume::D3D12Interface *>(s.render_iface.get())->allowTearing ? "allowed"
                                                                                  : "not supported here",
           PanelMode());
#endif
  return true;
}

void Video::RequestShutdown() { state().shutting_down.store(true, std::memory_order_release); }

bool Video::IsShuttingDown() { return state().shutting_down.load(std::memory_order_acquire); }

void Video::BeginShutdown() {
  auto &s = state();
  s.shutting_down.store(true, std::memory_order_release);
  RenderThreadStop();
  GuestShadersStopPrewarm();
  PsoPrecacheStop();
  PsoCacheFlushIfDirty(true);
  FlushVulkanPipelineCache(true);
  if (s.quiesced)
    return;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
  while (!s.mutex.try_lock()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      EOT_WARN("[gpu] shutdown: a thread is still in the renderer; exiting without the drain");
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  s.ready = false;
  if (s.command_list_open && s.command_list) {
    s.command_list->end();
    s.command_list_open = false;
  }
  if (s.queue) {
    for (u32 i = 0; i < kNumFrames; ++i) {
      if (s.command_list_submitted[i] && s.fences[i]) {
        s.queue->waitForCommandFence(s.fences[i].get());
        s.command_list_submitted[i] = false;
      }
    }
  }
  s.quiesced = true;
}

void Video::Shutdown() {
  auto &s = state();
  std::unique_lock lock(s.mutex, std::try_to_lock);
  if (!lock.owns_lock() && !s.quiesced) {
    EOT_WARN("Shutdown: renderer busy, skipping GPU drain");
    return;
  }
  s.ready = false;
  if (s.command_list_open && s.command_list) {
    s.command_list->end();
    s.command_list_open = false;
  }
  if (s.queue) {
    for (u32 i = 0; i < kNumFrames; ++i) {
      if (s.command_list_submitted[i] && s.fences[i]) {
        s.queue->waitForCommandFence(s.fences[i].get());
        s.command_list_submitted[i] = false;
      }
    }
  }
#if !defined(EOT_D3D12)
  GuestSsboCacheResetAll(s);
#endif
  FrameGenShutdown(s);
  s.swap_framebuffers.clear();
  s.render_semaphores.clear();
  s.swap_chain.reset();
}

plume::RenderDevice *Video::HostDevice() { return state().device.get(); }

u32 Video::OutputWidth() {
  auto &s = state();
  return s.swap_chain ? s.swap_chain->getWidth() : 0;
}

u32 Video::OutputHeight() {
  auto &s = state();
  return s.swap_chain ? s.swap_chain->getHeight() : 0;
}

void Video::RequestResize() {
  state().resize_requested.store(true, std::memory_order_release);
}

void Video::SetGameplayActive(bool active) {
  state().gameplay_active.store(active, std::memory_order_release);
}

void Video::SuspendSurface() {
  auto &s = state();
  s.surface_suspended.store(true, std::memory_order_release);
  std::lock_guard lock(s.mutex);
  // Re-assert under the lock: a concurrent ResumeSurface that held the lock after the store
  // above may have cleared it, and the suspend must win if it serializes second.
  s.surface_suspended.store(true, std::memory_order_release);
  s.recover_swapchain_requested = false;
  s.recover_attempts = 0;
  s.recover_not_before_ns = 0;
  if (!s.ready || !s.device)
    return;
  if (s.command_list_open && s.command_list) {
    s.command_list->end();
    s.command_list_open = false;
  }
  if (s.queue) {
    for (u32 i = 0; i < kNumFrames; ++i) {
      if (s.command_list_submitted[i] && s.fences[i]) {
        s.queue->waitForCommandFence(s.fences[i].get());
        s.command_list_submitted[i] = false;
      }
    }
  }
#if !defined(EOT_D3D12)
  GuestSsboCacheResetAll(s);
#endif
  FrameGenWaitAllSlotFences(s);
  FrameGenReleaseSwapchainSync();
  FrameGenResetHistory();
  s.swap_framebuffers.clear();
  s.render_semaphores.clear();
  s.swap_chain.reset();
  FlushVulkanPipelineCache(true);
  EOT_INFO("[gpu] surface suspended");
}

void FlushVulkanPipelineCache(bool force) {
  auto &s = state();
  if (!s.device)
    return;
  static auto last_flush = std::chrono::steady_clock::now();
  const auto now = std::chrono::steady_clock::now();
  if (!force && now - last_flush < std::chrono::seconds(30))
    return;
  last_flush = now;
  std::filesystem::path root;
  if (auto *rt = rex::Runtime::instance())
    root = rt->cache_root();
  if (root.empty())
    root = rex::filesystem::GetUserFolder() / "renderer";
  const std::string vk_cache_path = VulkanPipelineCachePath(s, root);
  if (s.device->savePipelineCache(vk_cache_path, true)) {
    std::error_code ec;
    const auto bytes = std::filesystem::file_size(vk_cache_path, ec);
    EOT_INFO("[pso] saved Vulkan VkPipelineCache ({} bytes) to {}", ec ? 0ull : bytes,
             vk_cache_path);
  }
}

#if defined(__ANDROID__)
namespace {
using Sdl3AudioResumeFn = bool (*)();

Sdl3AudioResumeFn ResolveSdl3AudioResume() {
  static Sdl3AudioResumeFn fn = []() -> Sdl3AudioResumeFn {
    std::string dir;
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(&ResolveSdl3AudioResume), &info) && info.dli_fname) {
      const std::string self(info.dli_fname);
      const auto slash = self.find_last_of('/');
      if (slash != std::string::npos) {
        dir = self.substr(0, slash + 1);
      }
    }
    constexpr const char* kNames[] = {"librexapu-sdl3.so", "librexapu-sdl3rd.so",
                                      "librexapu-sdl3d.so"};
    for (const char* name : kNames) {
      void* handle = nullptr;
      if (!dir.empty()) {
        const std::string full = dir + name;
        handle = dlopen(full.c_str(), RTLD_LAZY | RTLD_NOLOAD);
      }
      if (!handle) {
        handle = dlopen(name, RTLD_LAZY | RTLD_NOLOAD);
      }
      if (handle) {
        auto resolved = reinterpret_cast<Sdl3AudioResumeFn>(
            dlsym(handle, "RexApuSdl3ResumeAudioDevice"));
        dlclose(handle);
        if (resolved) {
          return resolved;
        }
      }
    }
    return nullptr;
  }();
  return fn;
}

void ResumeSdl3AudioAfterSurface() {
  if (auto resume = ResolveSdl3AudioResume()) {
    if (!resume()) {
      EOT_WARN("[apu] SDL3 audio resume skipped: no open audio stream");
    }
  } else {
    EOT_WARN("[apu] SDL3 audio resume unavailable: RexApuSdl3ResumeAudioDevice not found");
  }
}
}  // namespace
#endif

namespace {

bool IsNullRenderWindow(plume::RenderWindow window) {
  return window == plume::RenderWindow{};
}

}  // namespace

void Video::UpdateNativeWindow(plume::RenderWindow window) {
  auto &s = state();
  std::lock_guard lock(s.mutex);
  if (IsNullRenderWindow(window) || s.native_window == window)
    return;
  s.native_window = window;
  if (!s.surface_suspended.load(std::memory_order_acquire)) {
    EOT_WARN("[gpu] native window changed while active; scheduling swap-chain rebuild");
    s.recover_swapchain_requested = true;
    s.recover_not_before_ns = 0;
    s.recover_attempts = 0;
  }
}

bool RecreateSwapChainLocked(VideoState &s, const char *reason) {
  if (!s.ready || !s.device || !s.queue)
    return false;
  plume::RenderWindow rw = s.native_window;
  if (IsNullRenderWindow(rw) && s.swap_chain)
    rw = s.swap_chain->getWindow();
  if (IsNullRenderWindow(rw)) {
    EOT_WARN("[present] swap-chain rebuild ({}) skipped: native window is null", reason);
    return false;
  }
  s.native_window = rw;

#if !defined(EOT_D3D12)
  GuestSsboCacheResetAll(s);
#endif
  // Retire all GPU work and the async frame-gen present thread before destroying images that
  // in-flight command buffers/presents may still reference.
  SubmitOpenListLocked(s);
  FrameGenFlushPresentThread();
  FrameGenWaitAllSlotFences(s);
  WaitAllSubmittedFramesLocked(s);
#if !defined(EOT_D3D12)
  auto *vk_queue = static_cast<plume::VulkanCommandQueue *>(s.queue.get());
  if (vk_queue && vk_queue->queue) {
    VkResult idle_result = VK_SUCCESS;
    {
      const std::scoped_lock queue_lock(*vk_queue->queue->mutex);
      idle_result = vkQueueWaitIdle(vk_queue->queue->vk);
    }
    if (idle_result == VK_ERROR_DEVICE_LOST) {
      EOT_ERROR("[present] vkQueueWaitIdle during swap-chain rebuild ({}) failed: device lost",
                reason);
      return false;
    }
    if (idle_result != VK_SUCCESS) {
      EOT_WARN("[present] vkQueueWaitIdle during swap-chain rebuild ({}) returned {:#010x}",
               reason, static_cast<u32>(idle_result));
    }
  }
#endif
  s.swap_framebuffers.clear();
  s.render_semaphores.clear();
  FrameGenReleaseSwapchainSync();
  FrameGenResetHistory();
  s.swap_chain.reset();

  constexpr uint32_t kMaxFrameLatency = 2;
  const uint32_t swap_image_count = Settings::FrameGenEnabled() ? 4u : (kNumFrames + 1);
  plume::RenderSwapChainDesc desc(rw, plume::RenderFormat::B8G8R8A8_UNORM, swap_image_count,
                                  s.present_wait, kMaxFrameLatency);
  auto chain = s.queue->createSwapChain(desc);
  if (chain) {
#if !defined(EOT_D3D12)
    static_cast<plume::VulkanSwapChain *>(chain.get())
        ->setForceFifoPresentMode(Settings::FrameGenEnabled() && FrameGenIsAvailable());
#endif
    chain->setVsyncEnabled(Settings::Vsync());
    if (chain->needsResize() || chain->getWidth() == 0)
      chain->resize();
  }
  if (!chain || chain->isEmpty()) {
    EOT_WARN("[present] swap-chain rebuild ({}) failed: swap chain empty/unavailable", reason);
    return false;
  }
  s.swap_chain = std::move(chain);
  if (!BuildSwapFramebuffers(s)) {
    EOT_WARN("[present] swap-chain rebuild ({}) failed: framebuffer creation failed", reason);
    s.swap_chain.reset();
    return false;
  }
  GetBlitPipeline(s, s.swap_chain->getFormat());
  s.bound_framebuffer = nullptr;
  s.bound_draw_targets_valid = false;
  s.bound_pipeline = nullptr;
  s.bound_ssbo_set = nullptr;
  return true;
}

void Video::ResumeSurface(rex::ui::Window *window) {
  auto &s = state();
  std::lock_guard lock(s.mutex);
  if (!s.ready || !s.device || !s.queue || !window)
    return;
  plume::RenderWindow rw = static_cast<plume::RenderWindow>(window->GetNativeWindowHandle());
  if (IsNullRenderWindow(rw)) {
    EOT_WARN("[gpu] ResumeSurface skipped: native window null");
    return;
  }
  const bool was_suspended = s.surface_suspended.load(std::memory_order_acquire);
  const bool window_changed = s.native_window != rw;
  s.native_window = rw;
  if (!was_suspended && !window_changed && !s.recover_swapchain_requested && s.swap_chain &&
      !s.swap_chain->isEmpty() && !s.swap_framebuffers.empty()) {
    return;
  }
  // The lifecycle suspension is over as soon as a valid foreground window is known. If the
  // rebuild below cannot complete yet, PresentLocked retries it with backoff using native_window
  // instead of waiting forever for another resume event that may never arrive.
  s.surface_suspended.store(false, std::memory_order_release);
  s.recover_not_before_ns = 0;
  s.recover_attempts = 0;
  if (!RecreateSwapChainLocked(s, "surface resume")) {
    s.recover_swapchain_requested = true;
    EOT_WARN("[gpu] surface resume pending; automatic swap-chain retry scheduled");
    return;
  }
  s.recover_swapchain_requested = false;
  EOT_INFO("[gpu] surface resumed ({}x{})", s.swap_chain->getWidth(), s.swap_chain->getHeight());
#if defined(__ANDROID__)
  ResumeSdl3AudioAfterSurface();
#endif
}

}
