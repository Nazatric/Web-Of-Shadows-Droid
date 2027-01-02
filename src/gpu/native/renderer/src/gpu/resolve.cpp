// gpu/resolve.cpp
// Copyright Rien Gupta <rgupta9@scu.edu>
// BSD 3-Clause

#include <sys/stat.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <mutex>
#include <string>

#include <rex/graphics/pipeline/texture/util.h>
#include <rex/graphics/xenos.h>

#include "core/logging.h"
#include "core/memory_helpers.h"
#include "gpu/wos_tiling.h"
#include "gpu/backend.h"
#include "gpu/d3d.h"
#include "gpu/device.h"
#include "gpu/gpu_timing.h"
#include "gpu/render_thread.h"

#include "gpu/draw.h"
#include "gpu/format.h"
#include "gpu/settings.h"
#include "gpu/patches/aspect_ratio.h"
#include "gpu/surfaces.h"
#include "gpu/textures.h"
#include "gpu/trace.h"
#include "gpu/taa.h"

namespace eot::gpu {

// WoS port (fix67): a resolve of a D24FS8 depth surface keeps the guest's 20e4 precision
// (copy_depth_f24_ps). wos_recomp.toml wos_depth_float24 = false turns it off.
extern "C" bool wos_depth_float24();
static bool Float24DepthResolve(const GuestSurface &surf) {
  static const bool on = wos_depth_float24();
  if (!on || !surf.isDepth || (surf.depthFormat != 1 && (surf.formatWord & 0x3F) != 23))
    return false;
  static bool logged = false;
  if (!logged) {
    logged = true;
    EOT_INFO("[resolve] depth resolves of D24FS8 surfaces keep 20e4 precision (fix67)");
  }
  return true;
}

namespace xe = rex::graphics::xenos;
namespace tu = rex::graphics::texture_util;

namespace {

bool MirrorAtScale(const GuestTexture &t, float kx, float ky) {
  return t.host.width == ScaleDimBy(t.width, kx) && t.host.height == ScaleDimBy(t.height, ky);
}

bool LocateAlias(const GuestTexture &d, const GuestTexture &t, i32 &tx, i32 &ty) {
  if (t.format != d.format || t.tiled != d.tiled)
    return false;
  const u32 pitch = ((d.fetch[0] >> 22) & 0x1FF) * 32;
  if (!pitch || pitch != ((t.fetch[0] >> 22) & 0x1FF) * 32)
    return false;
  const rex::graphics::FormatInfo *fi =
      rex::graphics::FormatInfo::Get(static_cast<u32>(d.format));
  if (!fi || fi->block_width != 1 || fi->block_height != 1)
    return false;
  const u32 bpb = fi->GetBytesPerBlock();
  if (bpb < 4)
    return false;
  u32 bpb_log2 = 0;
  while ((1u << bpb_log2) < bpb)
    ++bpb_log2;
  const bool t_after = t.baseAddress >= d.baseAddress;
  const u32 delta = t_after ? t.baseAddress - d.baseAddress : d.baseAddress - t.baseAddress;
  i32 ox = 0, oy = 0;
  if (d.tiled) {
    const u32 tile_bytes = 32 * 32 * bpb;
    const u32 tiles_per_row = pitch / 32;
    if (!tiles_per_row || delta % tile_bytes)
      return false;
    const u32 tile = delta / tile_bytes;
    ox = static_cast<i32>((tile % tiles_per_row) * 32);
    oy = static_cast<i32>((tile / tiles_per_row) * 32);
    if (tu::GetTiledOffset2D(ox, oy, pitch, bpb_log2) != static_cast<i32>(delta))
      return false;
  } else {
    const u32 row_bytes = pitch * bpb;
    oy = static_cast<i32>(delta / row_bytes);
    ox = static_cast<i32>((delta % row_bytes) / bpb);
  }
  tx = t_after ? ox : -ox;
  ty = t_after ? oy : -oy;
  return true;
}

i32 Signed6(u32 v) {
  v &= 0x3F;
  return v & 0x20 ? static_cast<i32>(v) - 64 : static_cast<i32>(v);
}

u32 ResolveStoreSwizzle(u32 fetch3) {
  const u32 sw = (fetch3 >> 1) & 0xFFF;
  constexpr u32 kSwapRedBlue = 0x60A;
  return (sw & 7) == 2 ? (0x80000000u | kSwapRedBlue) : 0u;
}

void ClearSource(VideoState &s, GuestSurface &surf, const float *clear_rgba, float clear_z) {
  FlushPendingResolveCopies(s);
  surf.redirectMirror.reset();
  float rgba[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!surf.isDepth && clear_rgba) {
    for (u32 i = 0; i < 4; ++i)
      rgba[i] = clear_rgba[i];
  }
  auto clear_image = [&](HostTexture &image) {
    HostTexture *colors[4] = {surf.isDepth ? nullptr : &image, nullptr, nullptr, nullptr};
    plume::RenderFramebuffer *fb =
        GetFramebuffer(s, colors, surf.isDepth ? 0u : 1u, surf.isDepth ? &image : nullptr);
    if (!fb)
      return;
    TransitionLocked(s, image,
                     surf.isDepth ? plume::RenderTextureLayout::DEPTH_WRITE
                                  : plume::RenderTextureLayout::COLOR_WRITE);
    if (s.bound_framebuffer != fb)
      s.command_list->setFramebuffer(fb);
    s.bound_framebuffer = fb;
    s.bound_draw_targets_valid = false;
    if (surf.isDepth)
      s.command_list->clearDepthStencil(true, FormatHasStencil(image.format), clear_z, 0, nullptr, 0);
    else
      s.command_list->clearColor(0, plume::RenderColor(rgba[0], rgba[1], rgba[2], rgba[3]), nullptr, 0);
    image.needsClear = false;
  };
  if (surf.host.valid())
    clear_image(surf.host);
  if (SurfaceHasSingle(surf))
    clear_image(surf.single);
  if (surf.isDepth)
    NoteSurfaceClearedDepth(surf, clear_z, 0, true, SurfaceHasSingle(surf));
  else
    NoteSurfaceClearedColor(surf, surf.host, rgba, true, true);
  surf.perfClears++;
}

bool CaptureResolve(u32 device_va, u32 flags, u32 src_rect_va, u32 dest_texture_va,
                    u32 dest_point_va, u32 dest_level, u32 clear_color_va, float clear_z,
                    ResolvePacket &pk) {
  pk = ResolvePacket{};
  pk.device_va = device_va;
  pk.flags = flags;
  pk.destVa = dest_texture_va;
  pk.destLevel = dest_level;
  pk.clearZ = clear_z;
  const DeviceView dev = Device(device_va);
  const u32 source = flags & 7;
  const bool depth_source = source == 4;
  pk.srcVa = depth_source ? dev.U32(dev::kDepthSurface)
                          : dev.U32(dev::kRenderTarget0 + 4 * (source & 3));
  if (pk.srcVa && !ReadSurfaceHeaderWords(pk.srcVa, pk.srcWords))
    pk.srcVa = 0;
  if (pk.srcVa)
    wos_tiling::UseDrawWords(pk.srcVa, pk.srcWords);  // WoS port: the surface drawn into
  if (src_rect_va) {
    pk.hasRect = true;
    for (u32 i = 0; i < 4; ++i)
      pk.rect[i] = mem::load<i32>(src_rect_va + 4 * i);
  }
  if (dest_point_va) {
    pk.hasPoint = true;
    pk.point[0] = mem::load<i32>(dest_point_va);
    pk.point[1] = mem::load<i32>(dest_point_va + 4);
  }
  if (clear_color_va) {
    pk.hasColor = true;
    for (u32 i = 0; i < 4; ++i)
      pk.rgba[i] = mem::f32at(clear_color_va + 4 * i);
  }
  if ((flags & 0x200) && !depth_source) {
    pk.dsVa = dev.U32(dev::kDepthSurface);
    if (pk.dsVa && !ReadSurfaceHeaderWords(pk.dsVa, pk.dsWords))
      pk.dsVa = 0;
  }
  return true;
}

}

void FlushPendingResolveCopies(VideoState &s) {
  const u32 n = s.pending_resolve_copy_count;
  if (!n)
    return;
  // The queue must survive until a command list can record it: never drop copies on the floor.
  if (!s.command_list_open || !s.command_list)
    return;
  s.pending_resolve_copy_count = 0;
  // Deferred shader-read transitions were requested before the copies, so they must be
  // recorded before them: the copies overwrite what those draws were about to read.
  FlushPendingTransitions(s);
  // WoS port (fix115): one barrier for every queued copy's source and destination, then the
  // copies themselves. This collapses 36 resolve copies (72 separate barriers, 36 render-pass
  // breaks) into one vkCmdPipelineBarrier and 36 vkCmdCopyImage on the same command buffer.
  // The GPU time of a deferred copy belongs to the "resolve" category, not to whichever draw
  // flushed the queue, so open that span here and close it after the copies.
  GpuTimingMark(s, s.command_list, kGpuCatResolve);
  HostTextureTransition transitions[2 * kMaxPendingResolveCopies];
  u32 transition_count = 0;
  for (u32 i = 0; i < n; ++i) {
    const PendingResolveCopy &c = s.pending_resolve_copies[i];
    const HostTextureTransition pair[2] = {
        {c.src, plume::RenderTextureLayout::COPY_SOURCE},
        {c.dst, plume::RenderTextureLayout::COPY_DEST}};
    for (const HostTextureTransition &t : pair) {
      bool seen = false;
      for (u32 k = 0; k < transition_count; ++k)
        seen |= transitions[k].host == t.host;
      if (!seen && transition_count < 2 * kMaxPendingResolveCopies)
        transitions[transition_count++] = t;
    }
  }
  TransitionManyLocked(s, transitions, transition_count);
  for (u32 i = 0; i < n; ++i) {
    const PendingResolveCopy &c = s.pending_resolve_copies[i];
    if (GpuTimingDiagActive(s))
      GpuTimingDiagMark(s, s.command_list,
                        std::format("resolve copy {:#x} {}x{} {}", c.dst_va, c.width, c.height,
                                    c.depth ? "depth" : "colour"));
    s.command_list->copyTextureRegion(
        plume::RenderTextureCopyLocation::Subresource(c.dst->texture.get(), c.level, 0),
        plume::RenderTextureCopyLocation::Subresource(c.src->texture.get(), 0, 0), c.dst_x,
        c.dst_y, 0, c.has_box ? &c.box : nullptr);
    s.perf.resolve_copies++;
  }
  GpuTimingMark(s, s.command_list, kGpuCatOther);
}

void QueueResolveCopy(VideoState &s, HostTexture &dst, u32 level, HostTexture &src, u32 dst_x,
                      u32 dst_y, const plume::RenderBox *box, u32 dst_va, u32 width, u32 height,
                      bool depth) {
  // Copies that read what a queued copy wrote (or overwrite what a queued copy reads) need the
  // queue retired first so the single layout barrier cannot reorder them.
  bool cross_dependency = false;
  for (u32 i = 0; i < s.pending_resolve_copy_count; ++i) {
    const PendingResolveCopy &c = s.pending_resolve_copies[i];
    cross_dependency |= c.dst == &src || c.src == &dst;
  }
  if (cross_dependency || s.pending_resolve_copy_count >= kMaxPendingResolveCopies)
    FlushPendingResolveCopies(s);
  if (!s.command_list_open) {
    // Nothing can record the copy and nothing would flush it before the destination is read, so
    // it is dropped exactly as the old inline path dropped it; say so once instead of hiding it.
    static bool warned = false;
    if (!warned) {
      warned = true;
      EOT_WARN("[resolve] copy {:#x} requested with no open command list; dropped", dst_va);
    }
    return;
  }
  PendingResolveCopy &c = s.pending_resolve_copies[s.pending_resolve_copy_count++];
  c.src = &src;
  c.dst = &dst;
  c.level = level;
  c.dst_x = dst_x;
  c.dst_y = dst_y;
  c.has_box = box != nullptr;
  c.depth = depth;
  c.dst_va = dst_va;
  c.width = width;
  c.height = height;
  if (box)
    c.box = *box;
}

void ResolveGuest(u32 device_va, u32 flags, u32 src_rect_va, u32 dest_texture_va,
                  u32 dest_point_va, u32 dest_level, u32 clear_color_va, float clear_z) {
  auto &s = state();
  if (!s.ready)
    return;
  const bool clear_only = TakeMovieResolveSkip();
  if (RenderThreadActive()) {
    RenderEnqueue enqueue;
    RenderCommand &c = enqueue.cmd();
    c.type = RenderCommandType::Resolve;
    if (CaptureResolve(device_va, flags, src_rect_va, dest_texture_va, dest_point_va, dest_level,
                       clear_color_va, clear_z, c.resolve)) {
      c.resolve.clearDestOnly = clear_only;
      enqueue.commit(false);
    }
    return;
  }
  ResolvePacket pk;
  if (!CaptureResolve(device_va, flags, src_rect_va, dest_texture_va, dest_point_va, dest_level,
                      clear_color_va, clear_z, pk))
    return;
  pk.clearDestOnly = clear_only;
  std::lock_guard video_lock(s.mutex);
  ReplayResolveLocked(s, pk);
}

static void ClearResolveDestination(VideoState &s, const ResolvePacket &pk) {
  FlushPendingResolveCopies(s);
  GuestSurface *surf = pk.srcVa ? GetGuestSurfaceWords(s, pk.srcVa, pk.srcWords) : nullptr;
  GuestTexture *dest = pk.destVa ? GetGuestTexture(s, pk.destVa, false) : nullptr;
  if (!surf || !dest || surf->isDepth)
    return;
  const plume::RenderFormat mirror_fmt =
      surf->host.format == plume::RenderFormat::R11G11B10_FLOAT
          ? surf->host.format
          : plume::RenderFormat::UNKNOWN;
  if (!EnsureResolveMirror(s, *dest, false, surf->scale, mirror_fmt, surf->scaleX) ||
      !dest->host.renderable)
    return;
  for (u32 m = 0; m < dest->host.mipLevels; ++m) {
    plume::RenderFramebuffer *fb = GetMipFramebuffer(s, *dest, m);
    if (!fb)
      continue;
    TransitionLocked(s, dest->host, plume::RenderTextureLayout::COLOR_WRITE);
    s.command_list->setFramebuffer(fb);
    s.command_list->clearColor(0, plume::RenderColor(0, 0, 0, 0), nullptr, 0);
  }
  s.bound_framebuffer = nullptr;
  s.bound_pipeline = nullptr;
  s.bound_draw_targets_valid = false;
  dest->host.needsClear = false;
  dest->uploaded = true;
  dest->uploadedUnlockSeq = ResourceUnlockSeq(dest->va);
  dest->contentSerial++;
  dest->lastUseFrame = s.guest_frames;
}

void ReplayResolveLocked(VideoState &s, const ResolvePacket &pk) {
  if (!s.ready)
    return;
  const u32 flags = pk.flags, dest_texture_va = pk.destVa, dest_level = pk.destLevel;
  const float clear_z = pk.clearZ;
  BeginCommandList(s);
  if (!s.command_list_open)
    return;
  if (pk.clearDestOnly) {
    ClearResolveDestination(s, pk);
    return;
  }
  EOT_CPU_ZONE("ResolveGuest");
  PerfScope perf_scope(s.perf.resolve_ms);
  s.perf.resolves++;
  if (pk.refresh)
    s.perf.resolve_refreshes++;
  FlushPendingTransitions(s);

  const u32 source = flags & 7;
  const bool depth_source = source == 4;
  const u32 src_va = pk.srcVa;
  GuestSurface *surf = src_va ? GetGuestSurfaceWords(s, src_va, pk.srcWords) : nullptr;
  if (!surf || !SurfaceHasImage(*surf)) {
    u32 n;
    if (DiagShouldLog(0x7001, &n))
      EOT_WARN("[resolve] source {} has no bound surface (flags {:#x})", source, flags);
    return;
  }
  surf->perfResolves++;

  GuestSurface *alias_src = nullptr;
  {
    PerfScope msaa_scope(s.perf.msaa_scan_ms);
    alias_src = FindMultisampleAliasSource(s, *surf);
  }
  // Source preparation (taking a depth image back from a mirror, resolving to the single
  // sample twin) is deferred until after the promoted-depth-strip no-op decision below, so a
  // handed-off whole-surface depth resolve leaves its image in the destination mirror for the
  // remaining strips of the same frame.
  HostTexture *src_host = nullptr;

  GuestTexture *dest = nullptr;
  {
    EOT_CPU_ZONE("resolve destination mirror");
    PerfScope mirror_scope(s.perf.resolve_mirror_ms);
    dest = dest_texture_va ? GetGuestTexture(s, dest_texture_va, false) : nullptr;
    const plume::RenderFormat mirror_fmt =
        (depth_source || surf->host.format == plume::RenderFormat::R11G11B10_FLOAT)
            ? surf->host.format
            : plume::RenderFormat::UNKNOWN;
    if (dest && !EnsureResolveMirror(s, *dest, depth_source, surf->scale, mirror_fmt, surf->scaleX))
      dest = nullptr;
  }

  i32 x0 = 0, y0 = 0, x1 = static_cast<i32>(surf->width), y1 = static_cast<i32>(surf->height);
  if (pk.hasRect) {
    x0 = pk.rect[0];
    y0 = pk.rect[1];
    x1 = pk.rect[2];
    y1 = pk.rect[3];
  }
  i32 dx = 0, dy = 0;
  if (pk.hasPoint) {
    dx = pk.point[0];
    dy = pk.point[1];
  }
  x0 = std::max(0, x0);
  y0 = std::max(0, y0);
  x1 = std::min(static_cast<i32>(surf->width), x1);
  y1 = std::min(static_cast<i32>(surf->height), y1);
  const i32 rw = x1 - x0, rh = y1 - y0;

  const bool whole_src = x0 == 0 && y0 == 0 && rw == static_cast<i32>(surf->width) &&
                         rh == static_cast<i32>(surf->height);
  bool redirect_hit = false;
  if (depth_source && surf->redirectMirror) {
    if (surf->content == GuestSurface::Content::Borrowed)
      SurfaceTakeBack(s, *surf, false, "resolve-redirect");
    const i32 hx = ScalePxBy(dx, surf->scaleX), hy = ScalePxBy(dy, surf->scale);
    if (dest == surf->redirectMirror.get() && whole_src && dest_level == 0 &&
        hx == surf->redirectX && hy == surf->redirectY) {
      redirect_hit = true;
    } else if (!SurfaceRedirectEnd(s, *surf)) {
      return;
    }
  }
  const bool src_is_region = redirect_hit;
  const i32 src_origin_x = src_is_region ? surf->redirectX : 0;
  const i32 src_origin_y = src_is_region ? surf->redirectY : 0;

  if (dest && rw > 0 && rh > 0 && dest_level < dest->host.mipLevels) {
    const i32 copy_exp = Signed6(flags >> 26);
    const i32 tex_exp = Signed6(dest->fetch[3] >> 13);
    const i32 rt_exp = surf->colorExpBias;
    const i32 net_exp = rt_exp + copy_exp + tex_exp;
    const float scale = 1.0f;
    {
      u32 n;
      const bool diag_now =
          Settings::DiagFrame() > 0 && s.guest_frames + 1 == static_cast<u64>(Settings::DiagFrame());
      if ((DiagShouldLog(0x7100 ^ dest_texture_va ^ (dest_level << 8), &n) && n == 0) || diag_now) {
        EOT_DEBUG("[resolve] {} {:#x} -> tex {:#x} mip {} rect {},{}-{},{} at {},{} exp rt{} "
                  "copy{} tex{} => x{} ({} -> host fmt {}) fetch=[{:08x} {:08x} {:08x} {:08x}] "
                  "base {:#x} pitch {} {}x{} {}",
                  depth_source ? "depth" : "color", src_va, dest_texture_va, dest_level, x0, y0,
                  x1, y1, dx, dy, rt_exp, copy_exp, tex_exp, std::ldexp(1.0f, net_exp),
                  static_cast<u32>(dest->format), static_cast<u32>(dest->host.format),
                  dest->fetch[0], dest->fetch[1], dest->fetch[2], dest->fetch[3],
                  dest->baseAddress, ((dest->fetch[0] >> 22) & 0x1FF) * 32, dest->width,
                  dest->height, dest->tiled ? "tiled" : "linear");
      }
    }
    std::shared_ptr<GuestTexture> dest_ref;
    if (auto it = s.textures.find(dest_texture_va); it != s.textures.end())
      dest_ref = it->second;
    auto mark = [&](GuestTexture &target, u32 level) {
      if (!target.resolveOwned)
        NoteResolveDestination(s, target);
      target.resolveOwned = true;
      target.resolveProvisional = false;
      target.uploaded = true;
      target.uploadedUnlockSeq = ResourceUnlockSeq(target.va);
      target.resolvedMipMask |= 1u << level;
      target.lastUseFrame = s.guest_frames;
      if (target.lastResolvedFrame && target.lastSampledFrame < target.lastResolvedFrame) {
        s.perf.dead_resolves++;
        target.perfDeadResolves++;
      }
      target.lastResolvedFrame = s.guest_frames;
      target.perfResolves++;
    };
    plume::RenderViewport last_resolve_vp;
    plume::RenderRect last_resolve_sc;
    bool resolve_dynamic_valid = false;
    // WoS port (fix115): one-time dump at guest frame 1500 of every resolve that cannot be
    // handed off, with the exact source/destination geometry so the persistent 36 partial copies
    // are identified from a device log (src_va, dst_va, src_size, rect, dst_size, fmt, level,
    // slice, route).
    auto dump_resolve = [&](GuestTexture &target, u32 level, i32 vx, i32 vy, i32 vw, i32 vh,
                            const char *route) {
      if (s.guest_frames + 1 != 1500)
        return;
      static u32 lines = 0;
      if (lines >= 96)
        return;
      ++lines;
      const i32 mip_w = static_cast<i32>(std::max(1u, target.width >> level));
      const i32 mip_h = static_cast<i32>(std::max(1u, target.height >> level));
      const bool whole = vx == 0 && vy == 0 && vw == static_cast<i32>(surf->width) &&
                         vh == static_cast<i32>(surf->height) && vw == mip_w && vh == mip_h;
      const bool covers = whole && target.host.mipLevels == 1;
      const i32 mip_w_host = static_cast<i32>(std::max(1u, target.host.width >> level));
      const i32 mip_h_host = static_cast<i32>(std::max(1u, target.host.height >> level));
      const bool whole_host = whole && src_host->width == static_cast<u32>(mip_w_host) &&
                              src_host->height == static_cast<u32>(mip_h_host);
      EOT_INFO("[resdump] t1500 {} part {} src {:#x} dst {:#x} src {}x{} host {}x{} fmt {} "
               "guest_cfmt {} guest_dfmt {} dst {}x{} host {}x{} mips {} arr {} fmt {} level {} "
               "slice 0 rect {},{},{},{} dstrect {},{} flags {:#x} alias {} depth {} whole_host {} "
               "covers {} samples {}",
               route, (level != 0 || !covers || !whole_host) ? 1 : 0, src_va, dest_texture_va,
               surf->width, surf->height, src_host->width, src_host->height,
               static_cast<u32>(src_host->format), static_cast<u32>(surf->colorFormat),
               static_cast<u32>(surf->depthFormat), target.width, target.height,
               target.host.width, target.host.height, target.host.mipLevels,
               target.host.arraySize, static_cast<u32>(target.host.format), level, vx, vy, vw,
               vh, dx, dy, flags, alias_src != nullptr, depth_source ? 1 : 0,
               whole_host ? 1 : 0, covers ? 1 : 0, src_host->sampleCount);
    };
    auto blit = [&](GuestTexture &target, u32 level, i32 vx, i32 vy, i32 vw, i32 vh, i32 sx0,
                    i32 sy0) -> bool {
      const i32 mip_w = static_cast<i32>(std::max(1u, target.width >> level));
      const i32 mip_h = static_cast<i32>(std::max(1u, target.height >> level));
      const bool whole = sx0 == 0 && sy0 == 0 && vx == 0 && vy == 0 &&
                         vw == static_cast<i32>(surf->width) &&
                         vh == static_cast<i32>(surf->height) && vw == mip_w && vh == mip_h;
      const bool same_format = src_host->format == target.host.format;
      // WoS port: clamp 7e3 (cfmt 3/12), the entry HDR bright-pass/downsample target (512x256),
      // and the final 1x1 exposure target to [0, 31.875] with NaN -> 0 so a single sun +Inf/NaN
      // pixel cannot poison exposure/bloom solid #FFFFFF white. Pure cfmt=7 bloom blur/upsample
      // passes (512x256..2x1) only filter already-clamped finite values and take zero-copy
      // hand-off instead of HelperBlit render passes + barriers.
      const bool pure_bloom_blur_or_up =
          surf->lastDrawPs == 0x6811817f35e83fecull ||
          surf->lastDrawPs == 0x06ec6133c7103323ull ||
          surf->lastDrawPs == 0x2773a0f76e1bfd30ull ||
          surf->lastDrawPs == 0x13db8eca70a7303aull ||
          surf->lastDrawPs == 0x071334874089be9cull;
      const bool clamp_entry =
          (target.width == 1 && target.height == 1) ||
          ((target.width >= 512 || target.height >= 256) && !pure_bloom_blur_or_up);
      // WoS port: clamp NaN/Inf at the entry bright-pass/downsample target (512x256) and final 1x1
      // exposure target for ALL HDR float formats (cfmt 3/12 R11G11B10F and cfmt 7 RGBA16F). Pure
      // bloom blur/upsample passes (<=256x128 or known bloom shaders) only filter already-clamped
      // finite values and skip HelperBlit render-pass breaks on Mali/Adreno TBDR (saving 8-17 ms on
      // Mali-G52/G57 and ~2.4 ms on Adreno 610).
      const bool small_hdr_bloom =
          !depth_source && target.width <= 512 && target.height <= 512 &&
          ((surf->colorFormat == 3 || surf->colorFormat == 12) ||
           (clamp_entry && surf->colorFormat == 7));
      const bool clampExposure1x1 =
          !depth_source && target.width == 1 && target.height == 1;
      const bool clamp7e3 =
          small_hdr_bloom || (Settings::ResolveClamp7e3() && !depth_source &&
                              (surf->colorFormat == 3 || surf->colorFormat == 12));
      const bool clampFixed = !depth_source && (surf->colorFormat == 4 || surf->colorFormat == 5);
      const bool reorder = !depth_source && ResolveStoreSwizzle(target.fetch[3]) != 0;
      const bool covers_image = whole && target.host.mipLevels == 1;
      const bool ms_src = src_host->sampleCount > 1;
      const GuestSurface &content_surf = alias_src ? *alias_src : *surf;
      const i32 rect_now[6] = {vx, vy, vw, vh, sx0, sy0};
      // WoS port: mirrors are swapped back on take-back now (no regret/take-back copy), so
      // only a diagnostic refresh still prefers the copy path over an image hand-off.
      const bool regretted = pk.refresh;
      if (target.resolvedSurfaceUid == content_surf.uid &&
          target.resolvedSurfaceSerial == content_surf.serial &&
          target.resolvedOwnSerial == target.contentSerial && target.resolvedLevel == level &&
          std::memcmp(target.resolvedRect, rect_now, sizeof(rect_now)) == 0 &&
          !target.host.needsClear && !reorder == !target.storeSwapRB) {
        s.perf.resolve_noops++;
        mark(target, level);
        return true;
      }
      if (Settings::DiagFrame() > 0 && s.guest_frames + 1 == static_cast<u64>(Settings::DiagFrame()))
        EOT_INFO("[diag] resolve {:#x} -> {:#x} not a no-op: uid {}/{} serial {}/{} own {}/{} level {}/{} "
                 "rect {},{},{},{},{},{}/{},{},{},{},{},{} needsClear {} reorder {} swap {}",
                 src_va, dest_texture_va, target.resolvedSurfaceUid, content_surf.uid,
                 target.resolvedSurfaceSerial, content_surf.serial, target.resolvedOwnSerial,
                 target.contentSerial, target.resolvedLevel, level, target.resolvedRect[0],
                 target.resolvedRect[1], target.resolvedRect[2], target.resolvedRect[3],
                 target.resolvedRect[4], target.resolvedRect[5], vx, vy, vw, vh, sx0, sy0,
                 target.host.needsClear, reorder, target.storeSwapRB);
      const bool target_overwritten = covers_image && src_host != &target.host &&
                                      target.borrower != surf &&
                                      (!alias_src || target.borrower != alias_src) && !depth_source;
      TextureReleaseBorrower(s, target, target_overwritten);
      if (target.aliasPending) {
        if (covers_image) {
          target.aliasPending = false;
          target.aliasSource.reset();
        } else {
          FlushAliasCopy(s, target);
          resolve_dynamic_valid = false;
        }
      }
      target.contentSerial++;
      target.resolvedSurfaceUid = content_surf.uid;
      target.resolvedSurfaceSerial = content_surf.serial;
      target.velocity = content_surf.isDepth ? velocity::HandleFor(content_surf, s.guest_frames)
                                             : VelocityHandle{};
      target.resolvedOwnSerial = target.contentSerial;
      target.resolvedLevel = level;
      std::memcpy(target.resolvedRect, rect_now, sizeof(rect_now));
      const float ky = surf->scale;
      const float kx_surf = surf->scaleX > 0.0f ? surf->scaleX : ky;
      const i32 mip_w_host = static_cast<i32>(std::max(1u, target.host.width >> level));
      const i32 mip_h_host = static_cast<i32>(std::max(1u, target.host.height >> level));
      const bool at_k = MirrorAtScale(target, kx_surf, ky);
      const float kx = at_k ? kx_surf : static_cast<float>(mip_w_host) / static_cast<float>(mip_w);
      const float k_out_y = at_k ? ky : static_cast<float>(mip_h_host) / static_cast<float>(mip_h);
      const i32 hx0 = ScalePxBy(vx, kx), hy0 = ScalePxBy(vy, k_out_y),
                hx1 = ScalePxBy(vx + vw, kx), hy1 = ScalePxBy(vy + vh, k_out_y);
      if (hx1 <= hx0 || hy1 <= hy0)
        return true;
      const i32 sx0h = ScalePxBy(sx0, kx_surf) + src_origin_x,
                sy0h = ScalePxBy(sy0, ky) + src_origin_y;
      const i32 sw = at_k ? hx1 - hx0 : ScalePxBy(sx0 + vw, kx_surf) - ScalePxBy(sx0, kx_surf);
      const i32 sh = at_k ? hy1 - hy0 : ScalePxBy(sy0 + vh, ky) - ScalePxBy(sy0, ky);
      if (!at_k) {
        u32 n;
        if (DiagShouldLog(0x7A00 ^ target.va ^ static_cast<u32>(ky * 1000.0f), &n) && n == 0)
          EOT_DEBUG("[resolve] {:#x} {}x{} at x{:.3f}/{:.3f} (tile {}) into {:#x} {}x{} fmt {}, a mirror made at "
                    "x{:.3f} ({}x{} host): drawn scaled, {}x{} -> {}x{} host",
                    src_va, surf->width, surf->height, kx_surf, ky, surf->baseTile, target.va, target.width,
                    target.height, static_cast<u32>(target.format), kx, target.host.width,
                    target.host.height, sw, sh, hx1 - hx0, hy1 - hy0);
      }
      const bool copy_fits = at_k && sx0h + (hx1 - hx0) <= static_cast<i32>(src_host->width) &&
                             sy0h + (hy1 - hy0) <= static_cast<i32>(src_host->height) &&
                             hx1 <= mip_w_host && hy1 <= mip_h_host;
      const bool whole_host = whole && src_host->width == static_cast<u32>(mip_w_host) &&
                              src_host->height == static_cast<u32>(mip_h_host);
      const bool own_image = src_host == &surf->single || src_host == &surf->host;
      if (Settings::DiagFrame() > 0 && s.guest_frames + 1 == static_cast<u64>(Settings::DiagFrame()) &&
          !depth_source && own_image)
        EOT_INFO("[diag] resolve {:#x} -> {:#x} hand-off gate: regretted {} dest {} "
                 "ms {} alias {} fmt {} scale {} level {} whole_host {} covers {} array {} depth {} "
                 "samples {} flags {}/{} dim {}/{} committed {}/{}",
                 src_va, dest_texture_va, regretted, &target == dest && dest_ref,
                 ms_src, alias_src != nullptr, same_format, scale, level, whole_host, covers_image,
                 target.host.arraySize,
                 target.host.depth, target.host.sampleCount, static_cast<u32>(target.host.desc.flags),
                 static_cast<u32>(src_host->desc.flags), static_cast<u32>(target.host.desc.dimension),
                 static_cast<u32>(src_host->desc.dimension), target.host.desc.committed,
                 src_host->desc.committed);
      if (!clampExposure1x1 && !clamp7e3 && !clampFixed && !regretted && &target == dest && dest_ref &&
          !ms_src && !alias_src && own_image && same_format && level == 0 &&
          at_k && whole_host && covers_image && target.host.arraySize == 1 && target.host.depth == 1 &&
          target.host.sampleCount == 1 &&
          target.host.desc.flags == src_host->desc.flags &&
          target.host.desc.dimension == src_host->desc.dimension &&
          target.host.desc.committed == src_host->desc.committed &&
          target.host.transientPool == src_host->transientPool) {
        if (target.storeSwapRB != reorder) {
          target.storeSwapRB = reorder;
          target.bindingGeneration++;
        }
        target.host.needsClear = false;
        FlushPendingResolveCopies(s);
        SurfaceTransferToMirror(s, *surf, *src_host, target, dest_ref);
        src_host = &target.host;
        mark(target, level);
        return true;
      }
      if (!clampExposure1x1 && !clamp7e3 && !clampFixed && !ms_src && !alias_src && same_format && copy_fits &&
          (!depth_source || whole_host) && (covers_image || !target.host.needsClear) &&
          (!reorder || covers_image)) {
        if (covers_image)
          target.host.needsClear = false;
        if (target.storeSwapRB != reorder) {
          target.storeSwapRB = reorder;
          target.bindingGeneration++;
        }
        const plume::RenderBox box(sx0h, sy0h, sx0h + (hx1 - hx0), sy0h + (hy1 - hy0));
        if (level != 0 || !covers_image || !whole_host)
          dump_resolve(target, level, vx, vy, vw, vh, "copy");
        {
          // WoS port: bounded copy provenance for the per-frame [copies: ...] line. Depth
          // copies and refresh copies are logged separately so a device log names each source,
          // destination, geometry and the hand-off condition that kept it a copy.
          const bool want = depth_source || regretted;
          static u32 copy_logged[2] = {0, 0};
          u32 &logged = copy_logged[depth_source ? 0 : 1];
          if (want && logged < 32) {
            ++logged;
            EOT_INFO("[copyreason] {} src {:#x} host {}x{} fmt {} -> dst {:#x} host {}x{} fmt {} "
                     "level {} rect {},{},{},{} dstrect {},{} scale {:.3f}/{:.3f} surf {}x{} "
                     "regret {} own {} dstref {} whole_host {} "
                     "covers {} at_k {} ms {} alias {} fmt_same {}",
                     depth_source ? "depth" : "regret", src_va, src_host->width, src_host->height,
                     static_cast<u32>(src_host->format), dest_texture_va, target.host.width,
                     target.host.height, static_cast<u32>(target.host.format), level, vx, vy, vw,
                     vh, hx0, hy0, kx_surf, ky, surf->width, surf->height, regretted ? 1 : 0,
                     own_image ? 1 : 0, (&target == dest && dest_ref) ? 1 : 0, whole_host ? 1 : 0,
                     covers_image ? 1 : 0, at_k ? 1 : 0, ms_src ? 1 : 0, alias_src ? 1 : 0,
                     same_format ? 1 : 0);
          }
        }
        QueueResolveCopy(s, target.host, level, *src_host, static_cast<u32>(hx0),
                         static_cast<u32>(hy0), whole_host ? nullptr : &box, dest_texture_va,
                         static_cast<u32>(hx1 - hx0), static_cast<u32>(hy1 - hy0), depth_source);
        // Record which hand-off condition kept this resolve on the copy path, so the
        // per-frame log tells us where the remaining copies come from.
        if (depth_source) {
          s.perf.copy_reason_depth++;
        } else if (&target != dest || !dest_ref || !own_image) {
          s.perf.copy_reason_mirror++;
        } else if (level != 0 || !covers_image || !whole_host) {
          s.perf.copy_reason_partial++;
        } else if (!(target.host.desc.flags == src_host->desc.flags &&
                     target.host.desc.dimension == src_host->desc.dimension &&
                     target.host.desc.committed == src_host->desc.committed &&
                     target.host.transientPool == src_host->transientPool)) {
          s.perf.copy_reason_meta++;
        } else {
          s.perf.copy_reason_other++;
        }
        mark(target, level);
        return true;
      }
      {
        // One-time gameplay audit of non-handed-off resolves (max 24 unique pairs) so device logs
        // pinpoint which resolves still hit HelperBlit instead of zero-copy hand-off.
        static u64 s_audit_frame = 0;
        static u32 s_audit_count = 0;
        if (s.gameplay_active.load(std::memory_order_acquire) && s_audit_count < 24) {
          if (!s_audit_frame)
            s_audit_frame = s.guest_frames + 120;
          if (s.guest_frames >= s_audit_frame && s.guest_frames < s_audit_frame + 2) {
            ++s_audit_count;
            EOT_INFO("[resolve-audit] t{} {} src={:#x} dst={:#x} src={}x{} host={}x{} cfmt={} "
                     "-> dst={}x{} host={}x{} fmt={} mips={} lvl={} whole={} covers={} "
                     "same_fmt={} own={} clamp7e3={} clampFix={} swizzle={} ms={} alias={} "
                     "flags={:#x} meta_ok={}",
                     s.guest_frames + 1, depth_source ? "depth" : "color", src_va, dest_texture_va,
                     surf->width, surf->height, src_host->width, src_host->height,
                     static_cast<u32>(surf->colorFormat), target.width, target.height,
                     target.host.width, target.host.height, static_cast<u32>(target.host.format),
                     target.host.mipLevels, level, whole_host ? 1 : 0, covers_image ? 1 : 0,
                     same_format ? 1 : 0, own_image ? 1 : 0, clamp7e3 ? 1 : 0, clampFixed ? 1 : 0,
                     reorder ? 1 : 0, ms_src ? 1 : 0, alias_src ? 1 : 0, flags,
                     (target.host.desc.flags == src_host->desc.flags &&
                      target.host.desc.committed == src_host->desc.committed &&
                      target.host.transientPool == src_host->transientPool)
                         ? 1
                         : 0);
          }
        }
        u32 n;
        const u32 key = 0x7500 ^ (static_cast<u32>(src_host->format) << 8) ^
                        static_cast<u32>(target.host.format) ^ (reorder ? 0x40000 : 0) ^
                        (alias_src ? 0x80000 : 0) ^ (depth_source ? 0x100000 : 0) ^
                        (ms_src ? 0x200000 : 0);
        if (DiagShouldLog(key, &n) && n == 0)
          EOT_DEBUG("[resolve] blit kept: host fmt {} -> {}{}{}{}{}", static_cast<u32>(src_host->format),
                   static_cast<u32>(target.host.format), reorder ? " reorder" : "",
                   alias_src ? " msaa-alias" : "", depth_source && !whole ? " depth-subrect" : "",
                   ms_src ? " multisampled-source" : "");
      }
      FlushPendingResolveCopies(s);
      plume::RenderFramebuffer *fb = nullptr;
      {
        EOT_CPU_ZONE("resolve framebuffer");
        PerfScope fb_scope(s.perf.resolve_fb_ms);
        fb = GetMipFramebuffer(s, target, level);
      }
      if (!fb)
        return false;
      auto *cmd = s.command_list;
      PerfScope bind_scope(s.perf.resolve_bind_ms);
      const HostTextureTransition transitions[] = {
          {src_host, plume::RenderTextureLayout::SHADER_READ},
          {&target.host, depth_source ? plume::RenderTextureLayout::DEPTH_WRITE
                                      : plume::RenderTextureLayout::COLOR_WRITE}};
      TransitionManyLocked(s, transitions, 2);
      const bool can_discard_pass =
          covers_image && whole_host &&
          !(depth_source && IsAffectedStockAdreno618CrashDriver(s.device.get()));
      if (target.host.needsClear) {
        for (u32 m = 0; m < target.host.mipLevels; ++m) {
          if (m == level && can_discard_pass)
            continue;
          plume::RenderFramebuffer *mfb = m == level ? fb : GetMipFramebuffer(s, target, m);
          if (!mfb)
            continue;
          if (s.bound_framebuffer != mfb) {
            cmd->setFramebuffer(mfb);
            s.bound_framebuffer = mfb;
          }
          s.bound_draw_targets_valid = false;
          if (target.host.isDepth)
            cmd->clearDepthStencil(true, FormatHasStencil(target.host.format), 0.0f, 0, nullptr, 0);
          else
            cmd->clearColor(0, plume::RenderColor(0, 0, 0, 0), nullptr, 0);
        }
        target.host.needsClear = false;
      }
      GpuTimingMark(s, cmd, depth_source ? kGpuCatResolveDepth : kGpuCatResolve);
      struct ResolveBlitTimingGuard {
        VideoState &state;
        ~ResolveBlitTimingGuard() { GpuTimingMark(state, state.command_list, kGpuCatOther); }
      } resolve_blit_timing_guard{s};
      if (GpuTimingDiagActive(s))
        GpuTimingDiagMark(s, cmd,
                          std::format("resolve blit {:#x} {}x{} {}{}", dest_texture_va, hx1 - hx0,
                                      hy1 - hy0, depth_source ? "depth" : "colour",
                                      ms_src ? " ms" : ""));
      if (target.storeSwapRB) {
        target.storeSwapRB = false;
        target.bindingGeneration++;
      }
      if (s.bound_framebuffer != fb) {
        cmd->setFramebuffer(fb);
        s.bound_framebuffer = fb;
      }
      if (can_discard_pass)
        cmd->discardOnNextPass();
      s.bound_draw_targets_valid = false;
      const plume::RenderFormat color_fmt = target.host.format;
      const u32 store_swizzle = depth_source ? 0u : ResolveStoreSwizzle(target.fetch[3]);
      // 1x1 exposure targets need blit_ps mode 3 (Extra.z == 3: NaN -> 0.4, clamp >= 0.02);
      // blit_fast_ps only implements the 7e3 clamp (Extra.z > 0.5: NaN -> 0, min 0), so keep
      // clampExposure1x1 on the full blit pipeline. (Wall-crawl black-3D-frame fix.)
      const bool use_fast_blit = !ms_src && !depth_source && !clampFixed && !clampExposure1x1 &&
                                 store_swizzle == 0u;
      plume::RenderPipeline *pso =
          ms_src ? GetResolveMsaaPipeline(s, depth_source ? target.host.format : color_fmt,
                                          src_host->sampleCount, depth_source)
          : depth_source ? GetDepthCopyPipeline(s, target.host.format, 1,
                                                 Float24DepthResolve(*surf))
          : use_fast_blit ? GetFastBlitPipeline(s, color_fmt)
                          : GetBlitPipeline(s, color_fmt);
      if (!pso)
        return false;
      if (level != 0 || !covers_image || !whole_host)
        dump_resolve(target, level, vx, vy, vw, vh, ms_src ? "blit-ms" : "blit");
      if (s.bound_pipeline != pso) {
        cmd->setPipeline(pso);
        s.bound_pipeline = pso;
      }
      plume::RenderViewport vp(static_cast<float>(hx0), static_cast<float>(hy0),
                               static_cast<float>(hx1 - hx0), static_cast<float>(hy1 - hy0), 0.0f,
                               1.0f);
      plume::RenderRect sc(hx0, hy0, hx1, hy1);
      if (!resolve_dynamic_valid ||
          std::memcmp(&last_resolve_sc, &sc, sizeof(last_resolve_sc)) != 0) {
        cmd->setScissors(&sc, 1);
        last_resolve_sc = sc;
      }
      if (!resolve_dynamic_valid ||
          std::memcmp(&last_resolve_vp, &vp, sizeof(last_resolve_vp)) != 0) {
        cmd->setViewports(&vp, 1);
        last_resolve_vp = vp;
      }
      resolve_dynamic_valid = true;
      CopyPushConstants pc;
      pc.resourceDescriptorIndex = BindTextureSRVLocked(s, *src_host);
      pc.resourceDescriptorIndex2 = store_swizzle;
      pc.param0 = scale;
      pc.param1 = 0.0f;
      pc.extra[2] = clampExposure1x1 ? 3.0f : (clamp7e3 ? 1.0f : (clampFixed ? 2.0f : 0.0f));
      const GuestSurface &src_surf = alias_src ? *alias_src : *surf;
      if (src_is_region) {
        pc.rect[0] = static_cast<float>(sx0h) / static_cast<float>(src_host->width);
        pc.rect[1] = static_cast<float>(sy0h) / static_cast<float>(src_host->height);
        pc.rect[2] = static_cast<float>(sx0h + sw) / static_cast<float>(src_host->width);
        pc.rect[3] = static_cast<float>(sy0h + sh) / static_cast<float>(src_host->height);
      } else {
        const float rx = static_cast<float>(src_surf.width) / static_cast<float>(surf->width);
        const float ry = static_cast<float>(src_surf.height) / static_cast<float>(surf->height);
        pc.rect[0] = static_cast<float>(sx0) * rx / static_cast<float>(src_surf.allocWidth);
        pc.rect[1] = static_cast<float>(sy0) * ry / static_cast<float>(src_surf.allocHeight);
        pc.rect[2] = static_cast<float>(sx0 + vw) * rx / static_cast<float>(src_surf.allocWidth);
        pc.rect[3] = static_cast<float>(sy0 + vh) * ry / static_cast<float>(src_surf.allocHeight);
      }
      bind_scope.stop();
      cmd->setGraphicsPushConstants(kCopyPushConstantRangeIndex, &pc,
                                    kCopyPushConstantByteOffset, sizeof(pc));
      {
        EOT_GPU_ZONE("resolve blit");
        cmd->drawInstanced(3, 1, 0, 0);
      }
      mark(target, level);
      return true;
    };

    const u32 mip_w = std::max(1u, dest->width >> dest_level);
    const u32 mip_h = std::max(1u, dest->height >> dest_level);
    const i32 vx = std::clamp(dx, 0, static_cast<i32>(mip_w));
    const i32 vy = std::clamp(dy, 0, static_cast<i32>(mip_h));
    const i32 vw = std::min(rw, static_cast<i32>(mip_w) - vx);
    const i32 vh = std::min(rh, static_cast<i32>(mip_h) - vy);
    if (whole_src && dest_level == 0 && !depth_source && vw > 0 && vh > 0 &&
        (vx != 0 || vy != 0 || vw < static_cast<i32>(mip_w) || vh < static_cast<i32>(mip_h))) {
      u32 n;
      if (DiagShouldLog(0x7900 ^ dest_texture_va ^ (static_cast<u32>(vw) << 12) ^ static_cast<u32>(vh), &n) && n == 0)
        EOT_DEBUG("[resolve] {:#x} {}x{} (alloc {}x{}, x{:.3f}, tile {}) covers part of texture {:#x} {}x{} fmt {} "
                  "(host {}x{}): {}x{} at {},{}, {}x{} host",
                  src_va, surf->width, surf->height, surf->allocWidth, surf->allocHeight, surf->scale, surf->baseTile,
                  dest_texture_va, dest->width, dest->height, static_cast<u32>(dest->format), dest->host.width,
                  dest->host.height, vw, vh, vx, vy, ScalePxBy(vw, surf->scale), ScalePxBy(vh, surf->scale));
    }
    // WoS port (fix122): the depth pass's predicated-tiling resolve arrives as three full-width
    // row strips (0,0,1280,256) (0,256,1280,256) (0,512,1280,208), and the guest issues the whole
    // set twice per frame for the same drawn surface (_014.log: 6 blits, resolve-depth 1.5-2.4
    // ms). Learn the strip shape from a frame whose strips cover the whole surface, then blit
    // the whole surface once per frame and no-op the rest while the surface is not redrawn.
    bool depth_strip_skip = false;
    bool depth_strip_promote = false;
    if (depth_source && !redirect_hit && !alias_src && vw > 0 && vh > 0 && dest_level == 0 &&
        dest->host.mipLevels == 1 && surf->width > 0 && surf->height > 0 &&
        dest->width == surf->width && dest->height == surf->height &&
        !(surf->width == 1024 && surf->height == 1024)) {
      const u64 frame = s.guest_frames;
      const bool band = vx == 0 && vw == static_cast<i32>(surf->width) && vy >= 0 &&
                        vy + vh <= static_cast<i32>(surf->height);
      if (!band) {
        // A sub-rect depth resolve means the predicated-tiling shape changed: drop the learned
        // full-surface promotion and let this rect take the normal blit path.
        surf->stripFullLearn = false;
        surf->stripFrame = ~0ull;
        surf->stripPromotedFrame = ~0ull;
        surf->stripPromotedTexture = nullptr;
        surf->stripBottom = 0;
        surf->stripCount = 0;
        surf->stripCovered = true;
      } else if (surf->stripPromotedFrame == frame &&
                 surf->stripPromotedSerial == surf->writeSerial &&
                 surf->stripPromotedDest == dest_texture_va &&
                 surf->stripPromotedLevel == dest_level &&
                 surf->stripPromotedTexture == dest->host.texture.get()) {
        depth_strip_skip = true;
      } else {
        const bool same_set = surf->stripFrame == frame &&
                              surf->stripSerial == surf->writeSerial &&
                              surf->stripDest == dest_texture_va &&
                              surf->stripLevel == dest_level;
        if (!same_set) {
          const bool new_frame = surf->stripFrame != frame;
          if (new_frame) {
            // The previous frame's strip set is complete. A promoted frame accumulated no
            // strips (stripCount stays 0), so the learned flag survives it. Promote only on a
            // new frame's first strip: a mid-frame redraw/destination switch is not evidence
            // that the whole surface is finished.
            const bool was_learned = surf->stripFullLearn;
            if (surf->stripCount >= 2)
              surf->stripFullLearn =
                  surf->stripCovered && surf->stripBottom == surf->height;
            if (!was_learned && surf->stripFullLearn) {
              u32 n;
              if (DiagShouldLog(0x7B121, &n) && n < 4)
                EOT_INFO("[strip122] learned depth strips t{} {:#x} {}x{} -> {:#x} ({} strips)",
                         frame + 1, src_va, surf->width, surf->height, dest_texture_va,
                         surf->stripCount);
            }
            if (surf->stripFullLearn)
              depth_strip_promote = true;
          } else if (surf->stripFullLearn && vy == 0 && vh < static_cast<i32>(surf->height)) {
            // A fresh top-to-bottom strip sequence started mid-frame (e.g. writeSerial changed
            // on the second predicated-tiling resolve pass); promote it to one whole copy too.
            depth_strip_promote = true;
          }
          surf->stripFrame = frame;
          surf->stripSerial = surf->writeSerial;
          surf->stripDest = dest_texture_va;
          surf->stripLevel = dest_level;
          surf->stripBottom = 0;
          surf->stripCount = 0;
          surf->stripCovered = true;
          if (depth_strip_promote) {
            surf->stripPromotedFrame = frame;
            surf->stripPromotedSerial = surf->writeSerial;
            surf->stripPromotedDest = dest_texture_va;
            surf->stripPromotedLevel = dest_level;
            surf->stripPromotedTexture = nullptr;
            static u32 s_strip122_logged = 0;
            if (s_strip122_logged < 4) {
              ++s_strip122_logged;
              EOT_INFO("[strip122] promote depth t{} {:#x} {}x{} -> {:#x} (whole-surface copy)",
                       frame + 1, src_va, surf->width, surf->height, dest_texture_va);
            }
          }
        }
        if (!depth_strip_promote) {
          if (static_cast<u32>(vy) > surf->stripBottom)
            surf->stripCovered = false;
          else
            surf->stripBottom = std::max(surf->stripBottom, static_cast<u32>(vy + vh));
          surf->stripCount++;
        }
      }
    }
    if (!depth_strip_skip) {
      // WoS port: when a non-depth borrowed surface is resolved to a *different* mirror,
      // peek directly at the live lender image instead of running a full-screen twin
      // take-back copy. The lender stays intact (zero black flicker) and no copy is needed.
      bool peeked_borrow = false;
      if (!depth_source && !alias_src && surf->content == GuestSurface::Content::Borrowed) {
        std::shared_ptr<GuestTexture> lender = surf->borrowed.lock();
        if (lender && lender.get() != dest && lender->host.valid()) {
          if (HostTexture *peek = SurfaceContentPeek(s, *surf)) {
            src_host = peek;
            peeked_borrow = true;
          }
        }
      }
      if (!peeked_borrow) {
        if (surf->content == GuestSurface::Content::Borrowed)
          SurfaceTakeBack(s, *surf, false, "resolve-src");
        if (alias_src) {
          if (depth_source && alias_src->content == GuestSurface::Content::Borrowed)
            SurfaceTakeBack(s, *alias_src, false, "resolve-alias");
          src_host = depth_source ? &alias_src->host : SurfaceContentPeek(s, *alias_src);
          if (!src_host)
            return;
          u32 n;
          if (DiagShouldLog(0x7400 ^ src_va, &n) && n == 0)
            EOT_DEBUG("[resolve] {:#x}: {}x{} {}x-msaa alias -> sampling {}x{} 1x surface {:#x}", src_va,
                     surf->width, surf->height, surf->msaaSamples, alias_src->width, alias_src->height,
                     alias_src->va);
        } else {
          src_host = depth_source ? &surf->host : &SurfaceContentImage(*surf);
        }
      }
      if (src_host->sampleCount > 1) {
        GuestSurface &src_surf = alias_src ? *alias_src : *surf;
        if (HostTexture *single = SurfaceColorSingle(s, src_surf))
          src_host = single;
      }
      if (!src_host->valid()) {
        u32 n;
        if (DiagShouldLog(0x7B00 ^ src_va, &n))
          EOT_WARN("[resolve] {:#x}: no image to read (the {}x image not made, no twin)", src_va,
                   surf->host.sampleCount);
        return;
      }
      if (redirect_hit)
        src_host = &surf->redirectMirror->host;
    }
    // WoS port: one-shot probe of the gameplay full 16f target right before the resolve path
    // consumes it (bounded to the first few resolves after gameplay becomes active), so the
    // device log separates "never rendered" from "lost in/after the resolve".
    if (!depth_strip_skip && !redirect_hit && vw > 0 && vh > 0 && !depth_source &&
        src_va == 0x82f70e08u && s.gameplay_active.load(std::memory_order_acquire) &&
        s.guest_frames >= 5 && s.probe_pre_resolve_count < 3) {
      ++s.probe_pre_resolve_count;
      EOT_INFO("[pixel-probe] pre-resolve gate t{} src {:#x} -> dst {:#x} flags {:#x} rect "
               "{},{},{},{} dstrect {},{},{}x{} content {} drawn {} host {}x{} fmt {} alias {} "
               "msaa {}",
               s.guest_frames, src_va, dest_texture_va, flags, x0, y0, x1, y1, vx, vy, vw, vh,
               static_cast<u32>(surf->content), surf->drawn ? 1 : 0, src_host->width,
               src_host->height, static_cast<u32>(src_host->format), alias_src ? 1 : 0,
               src_host->sampleCount);
      const u32 pw = std::min(4u, src_host->width), ph = std::min(4u, src_host->height);
      ProbeHostTextureRegionLocked(s, *src_host, "full16f/pre-resolve",
                                   (src_host->width - pw) / 2, (src_host->height - ph) / 2, pw,
                                   ph, false);
      resolve_dynamic_valid = false;
    }
    if (vw > 0 && vh > 0 && redirect_hit) {
      dest->contentSerial++;
      dest->resolvedSurfaceUid = surf->uid;
      dest->resolvedSurfaceSerial = surf->serial;
      dest->velocity = surf->isDepth ? velocity::HandleFor(*surf, s.guest_frames) : VelocityHandle{};
      dest->resolvedOwnSerial = dest->contentSerial;
      dest->resolvedLevel = dest_level;
      const i32 rect_now[6] = {vx, vy, vw, vh, x0, y0};
      std::memcpy(dest->resolvedRect, rect_now, sizeof(rect_now));
      dest->host.needsClear = false;
      s.perf.resolve_noops++;
      mark(*dest, dest_level);
    } else if (vw > 0 && vh > 0 && depth_strip_skip) {
      // The whole depth surface was copied to this destination earlier this frame (from the
      // same serial) and has not been redrawn since: nothing left to copy for this strip.
      s.perf.resolve_noops++;
    } else if (vw > 0 && vh > 0 && depth_strip_promote) {
      if (blit(*dest, dest_level, 0, 0, static_cast<i32>(surf->width),
                static_cast<i32>(surf->height), 0, 0)) {
        surf->stripPromotedTexture = dest->host.texture.get();
      } else {
        // Never let a failed whole-surface resolve turn later strips into blank no-ops.
        surf->stripPromotedFrame = ~0ull;
        surf->stripPromotedSerial = 0;
        surf->stripPromotedTexture = nullptr;
        surf->stripFullLearn = false;
        blit(*dest, dest_level, vx, vy, vw, vh, x0, y0);
      }
    } else if (vw > 0 && vh > 0) {
      blit(*dest, dest_level, vx, vy, vw, vh, x0, y0);
    }
    // WoS port (fix101): what was last written at this base, and in which format
    if (vw > 0 && vh > 0) {
      dest->resolveWriteSeq = ++s.resolve_write_seq;
      s.resolve_writes[dest->baseAddress] = {dest->resolveWriteSeq, static_cast<u32>(dest->format)};
    }
    if (!depth_source && !pk.refresh)
      dest->lastResolve = std::make_shared<ResolvePacket>(pk);
    if (depth_source && whole_src && dest_level == 0 && vw == rw && vh == rh &&
        surf->host.sampleCount == 1 && dest_ref && dest->host.isDepth && dest->host.renderable &&
        dest->host.sampleCount == 1 && dest->host.mipLevels == 1 && dest->host.arraySize == 1 &&
        dest->host.format == surf->host.format && surf->redirectPassFrame == s.guest_frames &&
        surf->redirectPasses >= 1 && surf->redirectPasses <= GuestSurface::kRedirectPasses &&
        MirrorAtScale(*dest, surf->scaleX, surf->scale) &&
        (dest->host.width > surf->host.width || dest->host.height > surf->host.height)) {
      const i32 hx = ScalePxBy(vx, surf->scaleX), hy = ScalePxBy(vy, surf->scale);
      if (hx >= 0 && hy >= 0 && hx + surf->host.width <= dest->host.width &&
          hy + surf->host.height <= dest->host.height) {
        GuestSurface::RedirectPrediction &p = surf->redirectPredictions[surf->redirectPasses - 1];
        const bool same = p.recordedFrame + 1 == s.guest_frames && p.mirror.lock() == dest_ref &&
                          p.texture == dest->host.texture.get() && p.x == hx && p.y == hy;
        p.streak = same ? p.streak + 1 : 0;
        p.recordedFrame = s.guest_frames;
        p.mirror = dest_ref;
        p.texture = dest->host.texture.get();
        p.x = hx;
        p.y = hy;
      }
    }

    if (dest_level == 0 && vw > 0 && vh > 0) {
      PerfScope alias_scope(s.perf.alias_scan_ms);
      const u64 gen = (s.texture_generation.load(std::memory_order_relaxed) << 20) ^
                      s.mirror_generation;
      if (s.resolve_alias_candidates_generation != gen) {
        s.resolve_alias_candidates_generation = gen;
        s.resolve_alias_candidates.clear();
        for (auto &[va, tex] : s.textures) {
          if (tex && tex->host.texture && tex->host.renderable)
            s.resolve_alias_candidates.push_back(tex.get());
        }
      }
      s.perf.alias_scanned += static_cast<u32>(s.resolve_alias_candidates.size());
      const u64 visit_token = ++s.resolve_alias_token;
      for (GuestTexture *t : s.resolve_alias_candidates) {
        const u32 alias_va = t->va;
        if (t == dest || !t->host.texture || !t->host.renderable ||
            t->host.isDepth != depth_source)
          continue;
        if (t->uploaded && !t->resolveOwned)
          continue;
        if (t->aliasVisitToken == visit_token)
          continue;
        t->aliasVisitToken = visit_token;
        i32 tx, ty;
        if (!LocateAlias(*dest, *t, tx, ty))
          continue;
        const i32 ax0 = vx - tx, ay0 = vy - ty;
        const i32 cx0 = std::max(ax0, 0), cy0 = std::max(ay0, 0);
        const i32 cx1 = std::min(ax0 + vw, static_cast<i32>(t->width));
        const i32 cy1 = std::min(ay0 + vh, static_cast<i32>(t->height));
        if (cx1 <= cx0 || cy1 <= cy0)
          continue;
        if (t->resolveProvisional &&
            (!EnsureResolveMirror(s, *t, depth_source, surf->scale,
                                  (depth_source || surf->host.format == plume::RenderFormat::R11G11B10_FLOAT)
                                      ? surf->host.format
                                      : plume::RenderFormat::UNKNOWN,
                                  surf->scaleX) ||
             !t->host.texture || !t->host.renderable || t->host.isDepth != depth_source))
          continue;
        {
          u32 n;
          if (DiagShouldLog(0x7300 ^ alias_va ^ dest_texture_va, &n) && n == 0)
            EOT_DEBUG("[resolve] {:#x} also lands in {:#x} ({}x{} base {:#x}) at {},{} ({}x{})",
                     dest_texture_va, alias_va, t->width, t->height, t->baseAddress, cx0, cy0,
                     cx1 - cx0, cy1 - cy0);
        }
        const bool deferrable =
            dest_ref.get() == dest && tx == 0 && ty == 0 && vx == 0 && vy == 0 &&
            vw == static_cast<i32>(dest->width) && vh == static_cast<i32>(dest->height) &&
            cx1 == static_cast<i32>(t->width) && cy1 == static_cast<i32>(t->height) &&
            MirrorAtScale(*dest, surf->scaleX, surf->scale) &&
            MirrorAtScale(*t, surf->scaleX, surf->scale) &&
            dest->host.valid() && t->host.mipLevels == 1 && t->host.arraySize == 1 &&
            t->host.depth == 1 && t->host.sampleCount == 1 && dest->host.sampleCount == 1 &&
            t->host.format == dest->host.format && t->host.width <= dest->host.width &&
            t->host.height <= dest->host.height &&
            (depth_source || ResolveStoreSwizzle(t->fetch[3]) == ResolveStoreSwizzle(dest->fetch[3]));
        std::shared_ptr<GuestTexture> t_ref;
        if (deferrable)
          if (auto it = s.textures.find(alias_va); it != s.textures.end() && it->second.get() == t)
            t_ref = it->second;
        if (t_ref) {
          TextureReleaseBorrower(s, *t);
          t->contentSerial++;
          t->aliasPending = true;
          t->aliasSource = dest_ref;
          t->aliasSourceImage = dest->host.texture.get();
          t->velocity = dest->velocity;
          auto &dependents = dest->aliasDependents;
          bool noted = false;
          for (const auto &weak : dependents)
            noted |= weak.lock() == t_ref;
          if (!noted) {
            std::erase_if(dependents, [](const std::weak_ptr<GuestTexture> &w) { return w.expired(); });
            dependents.push_back(t_ref);
          }
          s.perf.alias_deferred++;
          mark(*t, 0);
          continue;
        }
        blit(*t, 0, cx0, cy0, cx1 - cx0, cy1 - cy0, x0 + (cx0 - ax0), y0 + (cy0 - ay0));
      }
    }
    s.bound_pipeline = nullptr;
    s.bound_framebuffer = nullptr;
  } else if (!dest) {
    u32 n;
    if (DiagShouldLog(0x7002 ^ dest_texture_va, &n))
      EOT_WARN("[resolve] destination {:#x} has no usable host mirror", dest_texture_va);
  }

  // WoS port: eot_diag_dump alone dumps guest frame 3000's resolves (no detail log needed)
  if (Settings::DiagDump() &&
      ((Settings::DiagFrame() > 0 && s.guest_frames + 1 == static_cast<u64>(Settings::DiagFrame())) ||
       s.guest_frames + 1 == static_cast<u64>(Settings::DumpFrame()))) {
    FlushPendingResolveCopies(s);
    static u32 k = 0;
    static u32 stats = 0;
    // WoS port: on the console, beside the log; only the first diagnostic frame's
    // scene-sized resolves (a 1080p dump is 6 MB) - and (fix34) each re-armed dump frame's
    static u64 first_frame = 0;
    static i32 armed_for = 0;
    if (!first_frame || (armed_for != Settings::DumpFrame() &&
                         s.guest_frames + 1 == static_cast<u64>(Settings::DumpFrame()))) {
      first_frame = s.guest_frames + 1;
      armed_for = Settings::DumpFrame();
      k = 0;
      stats = 0;
      ::mkdir("/app0/userdata/wos_recomp/dump", 0777);
    }
    const std::string path =
        std::format("/app0/userdata/wos_recomp/dump/f{}_r{:02}_{}_{:x}_to_{:x}.ppm",
                    s.guest_frames + 1, k++, depth_source ? "depth" : "color", src_va,
                    dest_texture_va);
    if (surf->host.sampleCount == 1 && first_frame == s.guest_frames + 1 && surf->width >= 512)
      DumpHostTextureLocked(s, surf->host, path.c_str(), depth_source ? 1.0f : 1.0f);
    // WoS port: the exact values each colour resolve left in its destination, any size
    if (!depth_source && dest && dest->host.texture && first_frame == s.guest_frames + 1 && s.command_list_open) {
      if (stats++ < 96) {
        const std::string label =
            std::format("resolve {:x} -> tex {:x} base {:x} {}x{} fmt {} rect {},{}-{},{} surf {}x{} scale {}",
                        src_va, dest_texture_va, dest->baseAddress, dest->width, dest->height,
                        static_cast<u32>(dest->format), x0, y0, x1, y1, surf->width, surf->height, surf->scale);
        LogHostTextureStatsLocked(s, dest->host, label.c_str());
      }
    }
    if (!s.command_list_open)
      return;
  }
  if (flags & 0x100)
    ClearSource(s, *surf, pk.hasColor ? pk.rgba : nullptr, clear_z);
  if ((flags & 0x200) && depth_source)
    ClearSource(s, *surf, nullptr, clear_z);
  else if (flags & 0x200) {
    if (GuestSurface *ds = pk.dsVa ? GetGuestSurfaceWords(s, pk.dsVa, pk.dsWords) : nullptr)
      ClearSource(s, *ds, nullptr, clear_z);
  }
  s.bound_framebuffer = nullptr;
  DrainHostDebugMessages(s, "resolve");
}

}
