// gpu/frame_ring.cpp
// Copyright Rien Gupta <rgupta9@scu.edu>
// BSD 3-Clause

#include <plume_render_interface.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#if defined(EOT_D3D12)
#include <plume_d3d12.h>
#else
#include <plume_vulkan.h>
#endif

#include "core/logging.h"
#include "gpu/render_thread.h"
#include "gpu/device.h"
#include "gpu/draw.h"
#include "gpu/frame_gen.h"
#include "gpu/gpu_timing.h"
#include "gpu/memory_report.h"
#include "gpu/format.h"
#include "gpu/taa.h"

namespace eot::gpu {

void DestroyHostTexture(VideoState &s, HostTexture &host);

namespace {

bool SameTextureShape(const HostTexture &pooled, const HostTexture &want,
                      const plume::RenderTextureDesc &d) {
  const plume::RenderTextureDesc &p = pooled.desc;
  return p.dimension == d.dimension && p.width == d.width && p.height == d.height &&
         p.depth == d.depth && p.mipLevels == d.mipLevels && p.arraySize == d.arraySize &&
         p.format == d.format && p.flags == d.flags &&
         p.multisampling.sampleCount == d.multisampling.sampleCount &&
         p.committed == d.committed &&
         pooled.viewDimension == want.viewDimension &&
         pooled.isDepth == want.isDepth;
}

constexpr f64 kHostTexturePoolSeconds = 10.0;
constexpr size_t kHostTexturePoolMax = 192;
constexpr u64 kHostTexturePoolMaxBytes = 256ull << 20;

void TrimHostTexturePool(VideoState &s) {
  while (!s.host_texture_pool.empty() && s.host_texture_pool_bytes > kHostTexturePoolMaxBytes) {
    auto &oldest = s.host_texture_pool.front();
    s.host_texture_pool_bytes -= std::min(s.host_texture_pool_bytes, oldest.bytes);
    DestroyHostTexture(s, oldest.host);
    s.host_texture_pool.erase(s.host_texture_pool.begin());
  }
}

}

void BeginCommandList(VideoState &s) {
  if (s.command_list_open)
    return;
  if (s.shutting_down.load(std::memory_order_acquire) || !s.pipeline_layout)
    return;
  const u32 cur = s.frame.load(std::memory_order_relaxed);
  s.command_list = s.command_lists[cur].get();
  s.command_list->begin();
#if !defined(EOT_D3D12)
  if (static_cast<plume::VulkanCommandList *>(s.command_list)->vk == VK_NULL_HANDLE) {
    EOT_ERROR("[gpu] BeginCommandList aborted: VulkanCommandList has null VkCommandBuffer");
    return;
  }
#endif
  if (!s.null_texture_barriers_submitted) {
    plume::RenderTextureBarrier barriers[kNullTextureDescriptorCount];
    for (u32 i = 0; i < kNullTextureDescriptorCount; ++i) {
      barriers[i] = plume::RenderTextureBarrier(s.null_textures[i].get(),
                                                plume::RenderTextureLayout::SHADER_READ);
    }
    s.command_list->barriers(plume::RenderBarrierStage::NONE, barriers,
                             kNullTextureDescriptorCount);
    s.null_texture_barriers_submitted = true;
  }
  s.command_list->setGraphicsPipelineLayout(s.pipeline_layout.get());
  s.command_list->setGraphicsDescriptorSet(s.texture_descriptor_set.get(), 0);
  if (!s.use_dynamic_ssbo && s.dummy_descriptor_set)
    s.command_list->setGraphicsDescriptorSet(s.dummy_descriptor_set.get(), 1);
  s.command_list->setGraphicsDescriptorSet(CubeTextureDescriptorSet(s), 2);
  s.command_list->setGraphicsDescriptorSet(s.sampler_descriptor_set.get(), 3);
  s.command_list_open = true;
  // Resolve copies queued before this list opened (see gpu/resolve.cpp) are recorded here.
  FlushPendingResolveCopies(s);
  GpuTimingFrameBegin(s, s.command_list, cur);
#if EOT_GPU_PROFILING
  SetGPUProfilerCommandList(static_cast<plume::D3D12CommandList *>(s.command_list)->d3d);
#endif
  s.bound_framebuffer = nullptr;
  s.bound_pipeline = nullptr;
  s.bound_draw_targets_valid = false;
  for (auto &stream : s.bound_vertex_streams)
    stream.valid = false;
  s.bound_index_stream.valid = false;
  for (u32 i = 0; i < 3; ++i) {
    s.bound_root_buffer[i] = nullptr;
    s.bound_root_offset[i] = 0;
  }
  s.bound_ssbo_set = nullptr;
  s.bound_ssbo_offsets[0] = s.bound_ssbo_offsets[1] = s.bound_ssbo_offsets[2] = ~0u;
  s.bound_spec = ~0u;
}

void SubmitOpenListLocked(VideoState &s) {
  if (!s.command_list_open)
    return;
  FlushPendingResolveCopies(s);
  const u32 cur = s.frame.load(std::memory_order_relaxed);
  FlushGeometryStaging(s);
  GpuTimingFrameEnd(s.command_list);
  s.command_lists[cur]->end();
  s.command_list_open = false;
  s.bound_framebuffer = nullptr;
  s.bound_pipeline = nullptr;
  s.bound_draw_targets_valid = false;
  for (auto &stream : s.bound_vertex_streams)
    stream.valid = false;
  s.bound_index_stream.valid = false;
  for (u32 i = 0; i < 3; ++i) {
    s.bound_root_buffer[i] = nullptr;
    s.bound_root_offset[i] = 0;
  }
  s.bound_ssbo_set = nullptr;
  s.bound_ssbo_offsets[0] = s.bound_ssbo_offsets[1] = s.bound_ssbo_offsets[2] = ~0u;
  s.bound_spec = ~0u;
  // WoS port: flush persistently mapped upload/velocity buffers before the GPU reads them.
  // On non-coherent host memory (stock Adreno) unflushed writes stay invisible to the GPU
  // (black 3D/UI); on coherent memory (Mali/custom Turnip) these calls are no-ops.
  UploadRingFlushSlot(cur);
  velocity::FlushUploads();
  const plume::RenderCommandList *lists[] = {s.command_lists[cur].get()};
  s.queue->executeCommandLists(lists, 1, nullptr, 0, nullptr, 0, s.fences[cur].get());
  s.command_list_submitted[cur] = true;
}

void AdvanceAndWaitReused(VideoState &s) {
  const u32 slot = s.next_frame;
  s.frame.store(slot, std::memory_order_relaxed);
  s.next_frame = (slot + 1) % kNumFrames;
  s.command_list = s.command_lists[slot].get();
  if (s.command_list_submitted[slot]) {
    s.queue->waitForCommandFence(s.fences[slot].get());
    s.command_list_submitted[slot] = false;
    GpuTimingCollect(s, slot);
#if EOT_GPU_PROFILING
    if (auto *ctx = GpuProfilerCtx()) {
      TracyD3D12NewFrame(ctx);
      TracyD3D12Collect(ctx);
    }
#endif
  }
  FrameGenWaitSlotFence(s, slot);
  s.view_graveyard[slot].clear();
  s.framebuffer_graveyard[slot].clear();
  s.texture_graveyard[slot].clear();
  s.buffer_graveyard[slot].clear();
  DrainDescriptorSlotsLocked(s, slot);
  UploadRingResetFrame(slot);
}

void WaitAllSubmittedFramesLocked(VideoState &s) {
  if (!s.queue)
    return;
  for (u32 slot = 0; slot < kNumFrames; ++slot) {
    if (s.command_list_submitted[slot]) {
      s.queue->waitForCommandFence(s.fences[slot].get());
      s.command_list_submitted[slot] = false;
      GpuTimingCollect(s, slot);
    }
    FrameGenWaitSlotFence(s, slot);
    s.view_graveyard[slot].clear();
    s.framebuffer_graveyard[slot].clear();
    s.texture_graveyard[slot].clear();
    s.buffer_graveyard[slot].clear();
    DrainDescriptorSlotsLocked(s, slot);
  }
}

void ParkTexture(VideoState &s, std::unique_ptr<plume::RenderTexture> t) {
  if (!t)
    return;
  s.perf.host_parked++;
  NoteHostRelease(t.get());
  s.texture_graveyard[s.recording_slot()].push_back(std::move(t));
}

void ParkView(VideoState &s, std::unique_ptr<plume::RenderTextureView> v) {
  if (v)
    s.view_graveyard[s.recording_slot()].push_back(std::move(v));
}

void ParkFramebuffer(VideoState &s, std::unique_ptr<plume::RenderFramebuffer> f) {
  if (f)
    s.framebuffer_graveyard[s.recording_slot()].push_back(std::move(f));
}

void ParkBuffer(VideoState &s, std::unique_ptr<plume::RenderBuffer> b) {
  if (!b)
    return;
  NoteHostRelease(b.get());
  s.buffer_graveyard[s.recording_slot()].push_back(std::move(b));
}

void ParkHostTexture(VideoState &s, HostTexture &host) {
  FlushPendingResolveCopies(s);
  const u64 bytes = host.texture ? HostTextureBytes(host) : 0;
  if (host.texture && s.host_texture_pool.size() < kHostTexturePoolMax &&
      bytes <= kHostTexturePoolMaxBytes) {
    // Parked textures are not sampled while idle; release their descriptor slots now so
    // non-bindless fixed heaps do not stay occupied by pooled host images.
    ReleaseTextureSRVLocked(s, host);
    VideoState::PooledHostTexture entry;
    entry.host = std::move(host);
    entry.freedFrame = s.guest_frames;
    entry.bytes = bytes;
    s.host_texture_pool.push_back(std::move(entry));
    s.host_texture_pool_bytes += bytes;
    host = HostTexture{};
    TrimHostTexturePool(s);
    return;
  }
  DestroyHostTexture(s, host);
}

void DestroyHostTexture(VideoState &s, HostTexture &host) {
  FlushPendingResolveCopies(s);
  ReleaseTextureSRVLocked(s, host);
  if (host.texture) {
    const auto *dead = host.texture.get();
    for (auto it = s.framebuffers.begin(); it != s.framebuffers.end();) {
      bool names_dead = false;
      for (u32 i = 0; i < it->second.attachmentCount; ++i)
        names_dead = names_dead || it->second.attachments[i] == dead;
      if (!names_dead) {
        ++it;
        continue;
      }
      if (s.bound_framebuffer == it->second.fb.get())
        s.bound_framebuffer = nullptr;
      ParkFramebuffer(s, std::move(it->second.fb));
      it = s.framebuffers.erase(it);
    }
  }
  for (auto &fb : host.mipFramebuffers)
    ParkFramebuffer(s, std::move(fb));
  host.mipFramebuffers.clear();
  for (auto &v : host.mipViews)
    ParkView(s, std::move(v));
  host.mipViews.clear();
  ParkView(s, std::move(host.depthView));
  ParkView(s, std::move(host.srv));
  ParkTexture(s, std::move(host.texture));
  host.layout = plume::RenderTextureLayout::UNKNOWN;
}

bool CreateOrRecycleHostTexture(VideoState &s, HostTexture &host,
                                const plume::RenderTextureDesc &desc, const char *tag,
                                plume::RenderPool *pool) {
  // A queued resolve copy may name this image; retire it before the image is replaced.
  FlushPendingResolveCopies(s);
  const bool renderable = (desc.flags & plume::RenderTextureFlag::RENDER_TARGET) ||
                          (desc.flags & plume::RenderTextureFlag::DEPTH_TARGET);
  const bool transient = pool != nullptr;
  for (size_t i = 0; i < s.host_texture_pool.size(); ++i) {
    auto &entry = s.host_texture_pool[i];
    if (entry.freedFrame + kNumFrames > s.guest_frames || entry.host.transientPool != transient ||
        !SameTextureShape(entry.host, host, desc))
      continue;
    HostTexture pooled = std::move(entry.host);
    s.host_texture_pool_bytes -= std::min(s.host_texture_pool_bytes, entry.bytes);
    s.host_texture_pool.erase(s.host_texture_pool.begin() + i);
    host.texture = std::move(pooled.texture);
    host.desc = pooled.desc;
    host.srv = std::move(pooled.srv);
    host.descriptorIndex = pooled.descriptorIndex;
    host.swizzledSrvs = std::move(pooled.swizzledSrvs);
    host.mipViews = std::move(pooled.mipViews);
    host.mipFramebuffers = std::move(pooled.mipFramebuffers);
    host.depthView = std::move(pooled.depthView);
    host.transientPool = pooled.transientPool;
    host.layout = pooled.layout;
    host.needsClear = renderable;
    s.perf.host_tex_recycled++;
    RetagHostAllocation(host.texture.get(), tag, desc);
    return true;
  }
  host.texture = CreateHostTexture(s.device.get(), desc, tag, pool);
  host.transientPool = transient && host.texture != nullptr;
  if (!host.texture && transient)
    host.texture = CreateHostTexture(s.device.get(), desc, tag);
  host.desc = desc;
  host.desc.optimizedClearValue = nullptr;
  host.layout = plume::RenderTextureLayout::UNKNOWN;
  host.needsClear = renderable && host.texture != nullptr;
  return host.texture != nullptr;
}

void EvictHostTexturePool(VideoState &s) {
  size_t i = 0;
  while (i < s.host_texture_pool.size()) {
    const bool idle = FrameAgeSeconds(s, s.host_texture_pool[i].freedFrame) > kHostTexturePoolSeconds;
    const bool over = s.host_texture_pool.size() > kHostTexturePoolMax ||
                      s.host_texture_pool_bytes > kHostTexturePoolMaxBytes;
    if (!idle && !over) {
      ++i;
      continue;
    }
    s.host_texture_pool_bytes -= std::min(s.host_texture_pool_bytes, s.host_texture_pool[i].bytes);
    DestroyHostTexture(s, s.host_texture_pool[i].host);
    s.host_texture_pool.erase(s.host_texture_pool.begin() + i);
  }
  s.perf.pool_size = static_cast<u32>(s.host_texture_pool.size());
}

void TransitionLocked(VideoState &s, HostTexture &host, plume::RenderTextureLayout layout) {
  if (!host.texture || host.layout == layout || !s.command_list_open)
    return;
  if (s.defer_shader_read_transitions && layout == plume::RenderTextureLayout::SHADER_READ &&
      s.pending_transition_count < kMaxPendingTransitions) {
    s.pending_transitions[s.pending_transition_count++] = {&host, layout};
    return;
  }
  const HostTextureTransition transition{&host, layout};
  TransitionManyLocked(s, &transition, 1);
}

void TransitionManyLocked(VideoState &s, const HostTextureTransition *transitions, u32 count) {
  if (!transitions || !count || !s.command_list_open)
    return;
  thread_local std::vector<plume::RenderTextureBarrier> barriers;
  barriers.clear();
  plume::RenderBarrierStages stages = plume::RenderBarrierStage::NONE;
  // WoS port (fix115): issue one vkCmdPipelineBarrier for every resource in the batch instead
  // of splitting at 8. Fewer pipeline barriers, and one endActiveRenderPass per batch.
  for (u32 i = 0; i < count; ++i) {
    HostTexture *host = transitions[i].host;
    const plume::RenderTextureLayout layout = transitions[i].layout;
    if (!host || !host->texture || host->layout == layout)
      continue;
    barriers.emplace_back(host->texture.get(), layout);
    if (layout == plume::RenderTextureLayout::COPY_SOURCE ||
        layout == plume::RenderTextureLayout::COPY_DEST)
      stages |= plume::RenderBarrierStage::COPY;
    else
      stages |= plume::RenderBarrierStage::GRAPHICS;
    host->layout = layout;
  }
  if (barriers.empty())
    return;
  s.command_list->barriers(stages, barriers.data(), static_cast<u32>(barriers.size()));
  s.perf.texture_barrier_calls++;
  s.perf.texture_barrier_resources += static_cast<u32>(barriers.size());
}

}

namespace eot::gpu {

namespace {

constexpr u64 kChunkSize = 32ull * 1024 * 1024;
constexpr u64 kGuestSsboTailGuard = 4096u;

struct Chunk {
  std::unique_ptr<plume::RenderBuffer> buffer;
  u8 *cpu = nullptr;
  u64 capacity = 0;
  u64 used = 0;
  u64 gpuVa = 0;
};

struct Ring {
  std::vector<Chunk> chunks[kNumFrames];
  u64 frame_bytes[kNumFrames] = {};
};

Ring &ring() {
  static Ring r;
  return r;
}

bool MakeChunk(Chunk &chunk, u64 size) {
  auto &s = state();
  plume::RenderBufferDesc desc = plume::RenderBufferDesc::UploadBuffer(size);
  desc.flags = plume::RenderBufferFlag::VERTEX | plume::RenderBufferFlag::INDEX |
               plume::RenderBufferFlag::CONSTANT;
  if (s.use_dynamic_ssbo)
    desc.flags |= plume::RenderBufferFlag::STORAGE;
  chunk.buffer = CreateHostBuffer(s.device.get(), desc, "upload-ring");
  if (!chunk.buffer)
    return false;
  chunk.cpu = static_cast<u8 *>(chunk.buffer->map());
  if (!chunk.cpu) {
    EOT_ERROR("upload ring: map() failed for a {} byte chunk", size);
    chunk.buffer.reset();
    return false;
  }
  chunk.capacity = size;
  chunk.used = 0;
#if defined(EOT_D3D12)
  chunk.gpuVa = static_cast<plume::D3D12Buffer *>(chunk.buffer.get())->d3d->GetGPUVirtualAddress();
#else
  chunk.gpuVa = chunk.buffer->getDeviceAddress();
  if (!chunk.gpuVa && !s.use_dynamic_ssbo) {
    EOT_ERROR("upload ring: the device gave the chunk no buffer device address (VK_KHR_buffer_device_address)");
    chunk.buffer->unmap();
    chunk.buffer.reset();
    return false;
  }
#endif
  return true;
}

}

bool UploadRingInit() {
  auto &r = ring();
  for (u32 i = 0; i < kNumFrames; ++i) {
    r.chunks[i].clear();
    Chunk c;
    if (!MakeChunk(c, kChunkSize))
      return false;
    r.chunks[i].push_back(std::move(c));
  }
  return true;
}

static std::mutex g_ring_mutex;
static std::atomic<u64> g_ring_epoch{0};
u64 UploadRingEpoch() { return g_ring_epoch.load(std::memory_order_acquire); }

void UploadRingResetFrame(u32 slot) {
  std::lock_guard lock(g_ring_mutex);
  auto &r = ring();
  g_ring_epoch.fetch_add(1, std::memory_order_acq_rel);
  auto &chunks = r.chunks[slot];
  for (size_t i = 0; i < chunks.size(); ++i)
    chunks[i].used = 0;
  if (chunks.size() > 4) {
#if !defined(EOT_D3D12)
    GuestSsboCacheResetSlot(state(), slot);
#endif
    while (chunks.size() > 4) {
      chunks.back().buffer->unmap();
      chunks.pop_back();
    }
  }
  r.frame_bytes[slot] = 0;
}

bool UploadAllocate(u64 size, u64 alignment, UploadAlloc *out) {
  *out = UploadAlloc{};
  if (size == 0)
    return false;
  auto &s = state();
  auto &r = ring();
  if (alignment == 0)
    alignment = 1;
  const u64 tail_guard = s.use_dynamic_ssbo ? kGuestSsboTailGuard : 0u;
  std::lock_guard lock(g_ring_mutex);
  const u32 slot = s.recording_slot();
  auto &chunks = r.chunks[slot];
  for (u32 attempt = 0; attempt < 2; ++attempt) {
    for (auto &c : chunks) {
      const u64 start = (c.used + alignment - 1) / alignment * alignment;
      if (start + size + tail_guard <= c.capacity) {
        out->buffer = c.buffer.get();
        out->offset = start;
        out->cpu = c.cpu + start;
        out->size = size;
        out->gpuVa = c.gpuVa ? c.gpuVa + start : 0;
        c.used = start + size;
        r.frame_bytes[slot] += size;
        return true;
      }
    }
    Chunk c;
    const u64 want = size + alignment + tail_guard > kChunkSize ? size + alignment + tail_guard : kChunkSize;
    if (!MakeChunk(c, want))
      return false;
    chunks.push_back(std::move(c));
  }
  return false;
}

bool UploadBytes(const void *src, u64 size, u64 alignment, UploadAlloc *out) {
  if (!UploadAllocate(size, alignment, out))
    return false;
  std::memcpy(out->cpu, src, size);
  return true;
}

u64 UploadRingBytesThisFrame() {
  auto &s = state();
  return ring().frame_bytes[s.recording_slot()];
}

u64 UploadRingCapacityBytes(u32 *chunks) {
  std::lock_guard lock(g_ring_mutex);
  u64 bytes = 0;
  u32 n = 0;
  for (const auto &slot : ring().chunks) {
    for (const Chunk &c : slot) {
      bytes += c.capacity;
      n++;
    }
  }
  if (chunks)
    *chunks = n;
  return bytes;
}

}

namespace eot::gpu {

void UploadRingFlushSlot(u32 slot) {
  if (slot >= kNumFrames)
    return;
  std::lock_guard lock(g_ring_mutex);
  for (auto &c : ring().chunks[slot]) {
    if (c.buffer && c.used > 0)
      c.buffer->flushMappedRange(0, c.used);
  }
}

u32 AllocateDescriptorSlotInternal(VideoState &s, bool use_cube) {
  bool use_cube_heap = use_cube && s.cube_descriptor_set != nullptr;
  auto &free_list = use_cube_heap ? s.cube_descriptor_free_list : s.descriptor_free_list;
  auto &slot_used = use_cube_heap ? s.cube_descriptor_slot_used : s.descriptor_slot_used;
  u32 &active = use_cube_heap ? s.cube_descriptor_active : s.descriptor_active;
  u32 &peak = use_cube_heap ? s.cube_descriptor_peak : s.descriptor_peak;
  u64 &recycled = use_cube_heap ? s.cube_descriptor_recycled : s.descriptor_recycled;
  while (!free_list.empty()) {
    const u32 slot = free_list.back();
    free_list.pop_back();
    if (slot < kNullTextureDescriptorCount || slot >= slot_used.size() || slot_used[slot])
      continue;
    slot_used[slot] = true;
    active++;
    peak = std::max(peak, active);
    recycled++;
    return slot;
  }
  return kInvalidDescriptorIndex;
}

u32 AllocateDescriptorSlot(VideoState &s) {
  return AllocateDescriptorSlotInternal(s, false);
}

void DrainDescriptorSlotsLocked(VideoState &s, u32 slot) {
  for (const auto &d : s.descriptor_graveyard[slot]) {
    const bool use_cube_heap = d.cube && s.cube_descriptor_set != nullptr;
    plume::RenderDescriptorSet *set =
        use_cube_heap ? s.cube_descriptor_set.get() : s.texture_descriptor_set.get();
    if (set) {
      set->setTexture(d.slot, s.null_textures[d.null_index].get(),
                      plume::RenderTextureLayout::SHADER_READ,
                      s.null_texture_views[d.null_index].get());
    }
    auto &slot_used = use_cube_heap ? s.cube_descriptor_slot_used : s.descriptor_slot_used;
    auto &free_list = use_cube_heap ? s.cube_descriptor_free_list : s.descriptor_free_list;
    u32 &active = use_cube_heap ? s.cube_descriptor_active : s.descriptor_active;
    if (d.slot >= kNullTextureDescriptorCount && d.slot < slot_used.size() && slot_used[d.slot]) {
      if (!use_cube_heap && d.overlay && d.slot >= s.overlay_descriptor_base &&
          d.slot < s.overlay_descriptor_end) {
        s.overlay_descriptor_free_list.push_back(d.slot);
      } else if (!use_cube_heap && d.resolve && d.slot >= s.resolve_descriptor_base &&
                 d.slot < s.resolve_descriptor_end) {
        s.resolve_descriptor_free_list.push_back(d.slot);
      } else {
        slot_used[d.slot] = false;
        if (active > 0)
          active--;
        free_list.push_back(d.slot);
      }
    }
  }
  s.descriptor_graveyard[slot].clear();
}

namespace {

u32 NullIndexFor(const HostTexture &host) {
  if (host.viewDimension == plume::RenderTextureViewDimension::TEXTURE_3D)
    return kNullTexture3DDescriptorIndex;
  if (host.viewDimension == plume::RenderTextureViewDimension::TEXTURE_CUBE)
    return kNullTextureCubeDescriptorIndex;
  return kNullTexture2DDescriptorIndex;
}

plume::RenderTextureViewDesc SamplingViewDesc(const HostTexture &host) {
  plume::RenderTextureViewDesc view_desc;
  view_desc.format = SampledViewFormat(host.format);
  view_desc.dimension = host.viewDimension;
  view_desc.mipLevels = host.mipLevels ? host.mipLevels : 1;
  return view_desc;
}

plume::RenderSwizzle ToHostSwizzle(u32 source) {
  switch (source & 7) {
  case 0:
    return plume::RenderSwizzle::R;
  case 1:
    return plume::RenderSwizzle::G;
  case 2:
    return plume::RenderSwizzle::B;
  case 3:
    return plume::RenderSwizzle::A;
  case 5:
    return plume::RenderSwizzle::ONE;
  default:
    return plume::RenderSwizzle::ZERO;
  }
}

u32 PublishView(VideoState &s, HostTexture &host, plume::RenderTextureView *view) {
  const bool use_cube_heap =
      s.cube_descriptor_set != nullptr &&
      host.viewDimension == plume::RenderTextureViewDimension::TEXTURE_CUBE;
  // On non-bindless split heaps, route render/resolve/depth targets to their dedicated reserved
  // slots first so heavy world texture churn can never starve the framebuffer into a black screen.
  if (!use_cube_heap && (host.isDepth || host.renderable) &&
      !s.resolve_descriptor_free_list.empty()) {
    const u32 rslot = s.resolve_descriptor_free_list.back();
    s.resolve_descriptor_free_list.pop_back();
    s.texture_descriptor_set->setTexture(rslot, host.texture.get(),
                                         plume::RenderTextureLayout::SHADER_READ, view);
    return rslot;
  }
  if (s.cube_descriptor_set && !s.device->getCapabilities().descriptorIndexing) {
    auto &free_list = use_cube_heap ? s.cube_descriptor_free_list : s.descriptor_free_list;
    const size_t low_water = use_cube_heap ? 8u : 32u;
    u64 &heap_idx = use_cube_heap ? s.descriptor_pressure_frame[1] : s.descriptor_pressure_frame[0];
    if (free_list.size() <= low_water && heap_idx != s.guest_frames) {
      heap_idx = s.guest_frames;
      ReclaimGuestTexturesForDescriptorPressure(s, use_cube_heap, use_cube_heap ? 16u : 48u);
    }
  }
  const u32 slot = AllocateDescriptorSlotInternal(s, use_cube_heap);
  if (slot == kInvalidDescriptorIndex) {
    u32 &exhausted = use_cube_heap ? s.cube_descriptor_exhausted : s.descriptor_exhausted;
    const u32 capacity = use_cube_heap ? s.cube_texture_count : s.bindless_texture_count;
    const u32 active = use_cube_heap ? s.cube_descriptor_active : s.descriptor_active;
    const u32 peak = use_cube_heap ? s.cube_descriptor_peak : s.descriptor_peak;
    exhausted++;
    if (exhausted <= 8) {
      EOT_ERROR("{} texture heap full at {} slots (active {}, peak {}, retired pending {}+{})",
                use_cube_heap ? "cube" : "bindless", capacity, active, peak,
                s.descriptor_graveyard[0].size(), s.descriptor_graveyard[1].size());
    }
    if (!s.device->getCapabilities().descriptorIndexing) {
      u32 heap_idx = use_cube_heap ? 1u : 0u;
      if (s.descriptor_pressure_frame[heap_idx] != s.guest_frames) {
        s.descriptor_pressure_frame[heap_idx] = s.guest_frames;
        ReclaimGuestTexturesForDescriptorPressure(s, use_cube_heap, use_cube_heap ? 16u : 48u);
      }
    }
    return kInvalidDescriptorIndex;
  }
  plume::RenderDescriptorSet *set =
      use_cube_heap ? s.cube_descriptor_set.get() : s.texture_descriptor_set.get();
  set->setTexture(slot, host.texture.get(), plume::RenderTextureLayout::SHADER_READ, view);
  return slot;
}

}

u32 BindStencilSRVLocked(VideoState &s, HostTexture &host) {
  if (!host.texture || !host.isDepth || !s.texture_descriptor_set)
    return kInvalidDescriptorIndex;
  if (host.stencilDescriptorIndex != kInvalidDescriptorIndex)
    return host.stencilDescriptorIndex;
#if defined(EOT_D3D12)
  if (host.format != plume::RenderFormat::D32_FLOAT_S8_UINT)
    return kInvalidDescriptorIndex;
  const u32 slot = AllocateDescriptorSlot(s);
  if (slot == kInvalidDescriptorIndex) {
    s.descriptor_exhausted++;
    if (s.descriptor_exhausted <= 8)
      EOT_ERROR("bindless texture heap full at {} slots (active {}, peak {})",
                s.bindless_texture_count, s.descriptor_active, s.descriptor_peak);
    return kInvalidDescriptorIndex;
  }
  D3D12_SHADER_RESOURCE_VIEW_DESC desc = {};
  desc.Format = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
  desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  if (host.sampleCount > 1) {
    desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
  } else {
    desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    desc.Texture2D.MipLevels = 1;
    desc.Texture2D.PlaneSlice = 1;
  }
  auto *set = static_cast<plume::D3D12DescriptorSet *>(s.texture_descriptor_set.get());
  auto *texture = static_cast<plume::D3D12Texture *>(host.texture.get());
  set->setSRV(slot, texture->d3d, &desc);
  s.perf.host_views++;
  host.stencilDescriptorIndex = slot;
  return slot;
#else
  return kInvalidDescriptorIndex;
#endif
}

void ReleaseTextureSRVLocked(VideoState &s, HostTexture &host) {
  const u32 null_index = NullIndexFor(host);
  const bool use_cube_heap =
      s.cube_descriptor_set != nullptr &&
      host.viewDimension == plume::RenderTextureViewDimension::TEXTURE_CUBE;
  s.texture_generation.fetch_add(1, std::memory_order_relaxed);
  if (host.descriptorIndex != kInvalidDescriptorIndex) {
    const bool is_overlay = !use_cube_heap && host.descriptorIndex >= s.overlay_descriptor_base &&
                            host.descriptorIndex < s.overlay_descriptor_end;
    const bool is_resolve = !use_cube_heap && host.descriptorIndex >= s.resolve_descriptor_base &&
                            host.descriptorIndex < s.resolve_descriptor_end;
    s.descriptor_graveyard[s.recording_slot()].push_back(
        {host.descriptorIndex, null_index, use_cube_heap, is_overlay, is_resolve});
    host.descriptorIndex = kInvalidDescriptorIndex;
  }
  if (host.stencilDescriptorIndex != kInvalidDescriptorIndex) {
    s.descriptor_graveyard[s.recording_slot()].push_back(
        {host.stencilDescriptorIndex, null_index, false});
    host.stencilDescriptorIndex = kInvalidDescriptorIndex;
  }
  for (auto &[swizzle, srv] : host.swizzledSrvs) {
    if (srv.descriptorIndex != kInvalidDescriptorIndex) {
      const bool is_resolve = !use_cube_heap && srv.descriptorIndex >= s.resolve_descriptor_base &&
                              srv.descriptorIndex < s.resolve_descriptor_end;
      s.descriptor_graveyard[s.recording_slot()].push_back(
          {srv.descriptorIndex, null_index, use_cube_heap, false, is_resolve});
    }
    if (srv.view)
      ParkView(s, std::move(srv.view));
  }
  host.swizzledSrvs.clear();
}

u32 BindOverlayTextureSRVLocked(VideoState &s, HostTexture &host) {
  if (!host.texture || !s.texture_descriptor_set)
    return kInvalidDescriptorIndex;
  if (host.descriptorIndex != kInvalidDescriptorIndex)
    return host.descriptorIndex;
  if (!host.srv) {
    s.perf.host_views++;
    host.srv = host.texture->createTextureView(SamplingViewDesc(host));
  }
  if (!host.srv)
    return kInvalidDescriptorIndex;
  if (!s.overlay_descriptor_free_list.empty()) {
    const u32 slot = s.overlay_descriptor_free_list.back();
    s.overlay_descriptor_free_list.pop_back();
    s.texture_descriptor_set->setTexture(slot, host.texture.get(),
                                         plume::RenderTextureLayout::SHADER_READ, host.srv.get());
    host.descriptorIndex = slot;
    return slot;
  }
  host.descriptorIndex = PublishView(s, host, host.srv.get());
  return host.descriptorIndex;
}

u32 BindTextureSRVLocked(VideoState &s, HostTexture &host) {
  if (!host.texture || !s.texture_descriptor_set)
    return kInvalidDescriptorIndex;
  if (host.descriptorIndex != kInvalidDescriptorIndex)
    return host.descriptorIndex;
  if (!host.srv) {
    s.perf.host_views++;
    host.srv = host.texture->createTextureView(SamplingViewDesc(host));
  }
  if (!host.srv)
    return kInvalidDescriptorIndex;
  host.descriptorIndex = PublishView(s, host, host.srv.get());
  return host.descriptorIndex;
}

u32 BindTextureSRVSwizzledLocked(VideoState &s, HostTexture &host, u32 swizzle) {
  swizzle &= 0xFFF;
  if (swizzle == kIdentityFetchSwizzle)
    return BindTextureSRVLocked(s, host);
  if (!host.texture || !s.texture_descriptor_set)
    return kInvalidDescriptorIndex;
  auto &entry = host.swizzledSrvs[swizzle];
  if (entry.descriptorIndex != kInvalidDescriptorIndex)
    return entry.descriptorIndex;
  if (!entry.view) {
    plume::RenderTextureViewDesc view_desc = SamplingViewDesc(host);
    view_desc.componentMapping = plume::RenderComponentMapping(
        ToHostSwizzle(swizzle), ToHostSwizzle(swizzle >> 3), ToHostSwizzle(swizzle >> 6),
        ToHostSwizzle(swizzle >> 9));
    s.perf.host_views++;
    entry.view = host.texture->createTextureView(view_desc);
  }
  if (!entry.view)
    return kInvalidDescriptorIndex;
  entry.descriptorIndex = PublishView(s, host, entry.view.get());
  return entry.descriptorIndex;
}

}
