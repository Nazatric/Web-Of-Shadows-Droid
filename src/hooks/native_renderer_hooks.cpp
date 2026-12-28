// Native Plume Vulkan renderer hooks for Spider-Man: Web of Shadows (Xbox 360).
// Adapted from oberon's wos_ps5_native_renderer / wos_ps5_headless / wos_ps5_native layers.
// When wos::native_renderer::Enabled() is false (XENOS FALLBACK), every hook falls straight
// through to the recompiled original (__imp__sub_XXXXXXXX).

#if defined(WOS_ENABLE_NATIVE_RENDERER)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <format>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <rex/logging/log_category.h>
#include <rex/memory/mapped_ptr.h>
#include <rex/ppc/hook.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/settings_registry.h>

#include "core/memory_helpers.h"
#include "gpu/d3d.h"
#include "gpu/native/native_renderer.h"
#include "gpu/wos_tiling.h"

extern "C" {
void wos_eot_ClearF(PPCContext& ctx, u8* base);
void wos_eot_SetViewport(PPCContext& ctx, u8* base);
void wos_eot_SetGammaRamp(PPCContext& ctx, u8* base);
void wos_eot_SetPWLGamma(PPCContext& ctx, u8* base);
void wos_eot_CreatePixelShader(PPCContext& ctx, u8* base);
void wos_eot_CreateVertexShader(PPCContext& ctx, u8* base);
void wos_eot_XGRegisterVertexShader(PPCContext& ctx, u8* base);
void wos_eot_UnlockResource(PPCContext& ctx, u8* base);
void wos_eot_SetTexture(PPCContext& ctx, u8* base);
void wos_eot_SetRenderTarget(PPCContext& ctx, u8* base);
void wos_eot_SetDepthStencilSurface(PPCContext& ctx, u8* base);
void wos_eot_SetIndices(PPCContext& ctx, u8* base);
void wos_eot_SetStreamSource(PPCContext& ctx, u8* base);
void wos_eot_DrawVertices(PPCContext& ctx, u8* base);
void wos_eot_DrawIndexedVertices(PPCContext& ctx, u8* base);
void wos_eot_BeginVertices(PPCContext& ctx, u8* base);
void wos_eot_Resolve(PPCContext& ctx, u8* base);
void wos_eot_Swap(PPCContext& ctx, u8* base);

uint64_t wos_rt_committed();
uint64_t wos_rt_executed();
void wos_rt_publish();
void wos_rt_wait(uint64_t seq);
bool wos_rt_active();
bool wos_facade_hidden(uint32_t device, uint32_t prim, uint32_t start, uint32_t count);
}

namespace {

inline uint32_t Be32(const uint8_t* p) {
  uint32_t v;
  std::memcpy(&v, p, 4);
  return __builtin_bswap32(v);
}

inline void PutBe32(uint8_t* p, uint32_t v) {
  v = __builtin_bswap32(v);
  std::memcpy(p, &v, 4);
}

inline uint32_t LoadGuest32(const uint8_t* base, uint32_t va) {
  uint32_t v;
  std::memcpy(&v, rex::memory::GuestPtr(const_cast<uint8_t*>(base), va), 4);
  return __builtin_bswap32(v);
}

inline void StoreGuest32(uint8_t* base, uint32_t va, uint32_t value) {
  value = __builtin_bswap32(value);
  std::memcpy(rex::memory::GuestPtr(base, va), &value, 4);
}

// --- PM4 Ring Register Mirror ------------------------------------------------

constexpr uint32_t kCursor = 48;
constexpr uint32_t kRegCount = 0x5000;

struct RegMirror {
  uint32_t v[kRegCount];
  uint8_t written[kRegCount];
  uint64_t write_serial[kRegCount];
  uint32_t shadow_seen[kRegCount];
  uint64_t shadow_serial[kRegCount];
  uint64_t serial;
  uint64_t gap_serial;
  uint32_t tex_dirty, stream_dirty;
  uint16_t tex_written;
  uint32_t state_written;
  uint16_t tex_shadow_init;
  uint32_t state_shadow_init;
  uint32_t im_load[2];
  uint32_t im_load_size[2];
  bool im_immediate[2];
};

struct StreamState {
  uint32_t device = 0;
  uint32_t last = 0;
  RegMirror* regs = nullptr;
};

std::mutex g_stream_lock;
std::atomic<uint64_t> g_overlay_inputs_epoch{1};
StreamState g_streams[4];

StreamState& StreamFor(uint32_t device) {
  StreamState* st = nullptr;
  for (StreamState& s : g_streams) {
    if (s.device == device) {
      st = &s;
      break;
    }
  }
  if (!st) {
    for (StreamState& s : g_streams) {
      if (!s.device) {
        s.device = device;
        st = &s;
        break;
      }
    }
  }
  if (!st) {
    st = &g_streams[device % 4];
  }
  if (!st->regs) {
    st->regs = new RegMirror;
    std::memset(st->regs, 0, sizeof(RegMirror));
    g_overlay_inputs_epoch.fetch_add(1, std::memory_order_relaxed);
  }
  return *st;
}

struct StateReg {
  uint32_t reg;
  uint32_t offset;
};

constexpr StateReg kStateRegs[] = {
    {0x2104, 0x28DC}, {0x2105, 0x28E0}, {0x2106, 0x28E4}, {0x2107, 0x28E8},
    {0x2108, 0x28EC}, {0x210C, 0x28FC}, {0x210D, 0x2900}, {0x210E, 0x2904},
    {0x2200, 0x2934}, {0x2201, 0x2938}, {0x2202, 0x293C}, {0x2205, 0x2948},
    {0x2209, 0x2958}, {0x220A, 0x295C}, {0x220B, 0x2960}, {0x2380, 0x2A50},
    {0x2381, 0x2A54}, {0x2382, 0x2A58}, {0x2383, 0x2A5C},
};

inline int StateRegIndex(uint32_t reg) {
  switch (reg) {
    case 0x2104: return 0;
    case 0x2105: return 1;
    case 0x2106: return 2;
    case 0x2107: return 3;
    case 0x2108: return 4;
    case 0x210C: return 5;
    case 0x210D: return 6;
    case 0x210E: return 7;
    case 0x2200: return 8;
    case 0x2201: return 9;
    case 0x2202: return 10;
    case 0x2205: return 11;
    case 0x2209: return 12;
    case 0x220A: return 13;
    case 0x220B: return 14;
    case 0x2380: return 15;
    case 0x2381: return 16;
    case 0x2382: return 17;
    case 0x2383: return 18;
    default: return -1;
  }
}

bool OverlayReads(uint32_t reg) {
  static const std::vector<uint8_t> table = [] {
    std::vector<uint8_t> t(kRegCount, 0);
    for (uint32_t r = 0x4800; r < 0x4860; ++r) {
      t[r] = 1;
    }
    for (const StateReg& sr : kStateRegs) {
      if (sr.reg < kRegCount) {
        t[sr.reg] = 1;
      }
    }
    return t;
  }();
  return reg < kRegCount && table[reg] != 0;
}

bool KnownOpcode(uint32_t op) {
  switch (op) {
    case 0x10: case 0x21: case 0x22: case 0x23: case 0x25: case 0x26: case 0x27: case 0x2B:
    case 0x2C: case 0x2D: case 0x2E: case 0x2F: case 0x34: case 0x35: case 0x36: case 0x37:
    case 0x3B: case 0x3C: case 0x3D: case 0x3E: case 0x3F: case 0x44: case 0x45: case 0x46:
    case 0x48: case 0x4A: case 0x4B: case 0x4F: case 0x50: case 0x51: case 0x52: case 0x53:
    case 0x54: case 0x55: case 0x56: case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C:
    case 0x5D: case 0x5E: case 0x60: case 0x61: case 0x62: case 0x63: case 0x64:
      return true;
    default:
      return false;
  }
}

const uint8_t* SpanEnd(const uint8_t* p, const uint8_t* end) {
  while (p + 4 <= end) {
    const uint32_t h = Be32(p);
    const uint32_t type = h >> 30;
    if (type == 2) {
      p += 4;
      continue;
    }
    if (type == 1) {
      if (p + 12 > end) {
        break;
      }
      p += 12;
      continue;
    }
    const uint32_t count = ((h >> 16) & 0x3FFF) + 1;
    const bool ok = type == 0 ? ((h & 0x7FFF) + (((h >> 15) & 1) ? 1 : count) <= 0x6000)
                              : KnownOpcode((h >> 8) & 0x7F);
    if (!ok || p + 4u * (1 + count) > end) {
      return p;
    }
    p += 4u * (1 + count);
  }
  return p;
}

void FakeOcclusionQuery(RegMirror& rm) {
  constexpr uint32_t kFakeSamples = 1000;
  const uint32_t addr = rm.v[0x2325];
  uint8_t* p = addr && eot::mem::gpu_readable(addr, 32) ? eot::mem::gpu<uint8_t>(addr) : nullptr;
  if (!p) {
    return;
  }
  uint32_t w[8];
  std::memcpy(w, p, sizeof w);
  constexpr uint32_t kFinished = 0xEDFEFFFFu;
  const bool end = w[4] == kFinished || w[5] == kFinished || w[2] == kFinished || w[3] == kFinished;
  std::memset(w, 0, sizeof w);
  if (end) {
    w[0] = kFakeSamples;
    w[4] = kFakeSamples;
  }
  std::memcpy(p, w, sizeof w);
}

void FakeScreenExtent(uint32_t address) {
  const uint32_t addr = address & ~3u;
  uint8_t* p = addr && eot::mem::gpu_readable(addr, 12) ? eot::mem::gpu<uint8_t>(addr) : nullptr;
  if (!p) {
    return;
  }
  static constexpr uint16_t kExtents[6] = {0, 8192 >> 3, 0, 8192 >> 3, 0, 1};
  for (int i = 0; i < 6; ++i) {
    p[2 * i] = static_cast<uint8_t>(kExtents[i] >> 8);
    p[2 * i + 1] = static_cast<uint8_t>(kExtents[i]);
  }
}

bool UsableTextureFetch(const uint32_t f[6]) {
  if ((f[0] & 3) != 2) {
    return false;
  }
  const uint32_t fmt = f[1] & 0x3F;
  const uint32_t base = f[1] & 0xFFFFF000u;
  if (!base || fmt < 2 || fmt > 0x3A) {
    return false;
  }
  const uint32_t dim = (f[5] >> 9) & 3;
  const uint32_t w = dim == 0 ? (f[2] & 0xFFFFFF) + 1 : (f[2] & 0x1FFF) + 1;
  const uint32_t h = dim == 0 ? 1 : ((f[2] >> 13) & 0x1FFF) + 1;
  if (w > 8192 || h > 8192 || dim == 0) {
    return false;
  }
  return eot::mem::gpu_readable(base, 256);
}

void ApplyConstants(uint32_t device, uint32_t index, uint32_t n, const uint8_t* data,
                    uint64_t mask[2]) {
  if (index >= 2048 || !n) {
    return;
  }
  n = std::min(n, 2048 - index);
  uint8_t* dst = eot::mem::at<uint8_t>(device + 0x780 + 4 * index);
  if (!dst) {
    return;
  }
  std::memcpy(dst, data, 4u * n);
  for (uint32_t b = index / 16; b <= (index + n - 1) / 16; ++b) {
    const uint32_t reg = b * 4;
    const uint32_t file = reg >= 256 ? 1 : 0;
    const uint32_t block = (reg & 255) / 4;
    mask[file] |= 1ull << (63 - block);
  }
}

void ParsePackets(StreamState& st, const uint8_t* p, const uint8_t* end, int depth,
                  bool apply_device, uint64_t mask[2]) {
  RegMirror& rm = *st.regs;
  const uint32_t device = st.device;
  auto write = [&](uint32_t reg, uint32_t value) {
    if (reg >= kRegCount) {
      return;
    }
    if (OverlayReads(reg)) {
      const uint32_t base = reg >= 0x4800 ? 0x4800 + (reg - 0x4800) / 6 * 6 : reg;
      const bool same = rm.written[reg] && rm.v[reg] == value &&
                        rm.write_serial[reg] > rm.gap_serial &&
                        rm.write_serial[reg] > rm.shadow_serial[base];
      if (!same) {
        g_overlay_inputs_epoch.store(g_overlay_inputs_epoch.load(std::memory_order_relaxed) + 1,
                                     std::memory_order_relaxed);
      }
    }
    if (reg >= 0x4800 && reg < 0x48C0) {
      const uint32_t off = reg - 0x4800;
      const bool tex = off < 0x60;
      const uint32_t base = tex ? 0x4800 + off / 6 * 6 : 0x4800 + (off & ~1u);
      const bool same = rm.written[reg] && rm.v[reg] == value &&
                        rm.write_serial[reg] > rm.gap_serial &&
                        rm.write_serial[reg] > rm.shadow_serial[base];
      if (!same) {
        if (tex) {
          rm.tex_dirty |= 1u << (off / 6);
        } else if (off >= 0xA0) {
          rm.stream_dirty |= 1u << (95 - off / 2);
        }
      }
    }
    if (reg >= 0x4800 && reg < 0x4860) {
      rm.tex_written |= static_cast<uint16_t>(1u << ((reg - 0x4800) / 6));
    } else if (const int si = StateRegIndex(reg); si >= 0) {
      rm.state_written |= 1u << static_cast<uint32_t>(si);
    }
    rm.v[reg] = value;
    rm.written[reg] = 1;
    rm.write_serial[reg] = rm.serial;
  };
  auto write_range = [&](uint32_t first, const uint8_t* data, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) {
      const uint32_t reg = first + i;
      if (reg >= 0x4000 && reg < 0x4800) {
        i += std::min(n - i, 0x4800 - reg) - 1;
        continue;
      }
      write(reg, Be32(data + 4 * i));
    }
    if (apply_device && first < 0x4800 && first + n > 0x4000) {
      const uint32_t lo = std::max(first, 0x4000u);
      const uint32_t hi = std::min(first + n, 0x4800u);
      ApplyConstants(device, lo - 0x4000, hi - lo, data + 4 * (lo - first), mask);
    }
  };
  while (p + 4 <= end) {
    const uint32_t h = Be32(p);
    const uint32_t type = h >> 30;
    if (type == 2) {
      p += 4;
      continue;
    }
    if (type == 1) {
      if (p + 12 > end) {
        break;
      }
      write(h & 0x7FF, Be32(p + 4));
      write((h >> 11) & 0x7FF, Be32(p + 8));
      p += 12;
      continue;
    }
    const uint32_t count = ((h >> 16) & 0x3FFF) + 1;
    if (p + 4u * (1 + count) > end) {
      break;
    }
    const uint8_t* d = p + 4;
    if (type == 0) {
      const uint32_t reg = h & 0x7FFF;
      if ((h >> 15) & 1) {
        for (uint32_t i = 0; i < count; ++i) {
          write(reg, Be32(d + 4 * i));
        }
      } else {
        write_range(reg, d, count);
      }
    } else {
      const uint32_t op = (h >> 8) & 0x7F;
      switch (op) {
        case 0x2D:  // SET_CONSTANT
          if (count >= 2) {
            static constexpr uint32_t kBase[5] = {0x4000, 0x4800, 0x4900, 0x4908, 0x2000};
            const uint32_t off = Be32(d);
            const uint32_t kind = (off >> 16) & 0xFF;
            if (kind <= 4) {
              write_range(kBase[kind] + (off & 0x7FF), d + 4, count - 1);
            }
          }
          break;
        case 0x55:
        case 0x56:
          if (count >= 2) {
            write_range(Be32(d) & 0xFFFF, d + 4, count - 1);
          }
          break;
        case 0x2F:  // LOAD_ALU_CONSTANT
          if (count >= 3) {
            static constexpr uint32_t kBase[5] = {0x4000, 0x4800, 0x4900, 0x4908, 0x2000};
            const uint32_t addr = Be32(d) & 0x3FFFFFFF;
            const uint32_t off = Be32(d + 4);
            const uint32_t kind = (off >> 16) & 0xFF;
            const uint32_t n = Be32(d + 8) & 0xFFF;
            if (kind <= 4 && n && (kind != 0 || apply_device) && eot::mem::gpu_readable(addr, 4 * n)) {
              if (const uint8_t* src = eot::mem::gpu<const uint8_t>(addr)) {
                write_range(kBase[kind] + (off & 0x7FF), src, n);
              }
            }
          }
          break;
        case 0x27:  // IM_LOAD
          if (count >= 2) {
            const uint32_t at = Be32(d);
            const uint32_t t = at & 3;
            if (t < 2) {
              rm.im_load[t] = at & ~3u;
              rm.im_load_size[t] = Be32(d + 4) & 0xFFFF;
              rm.im_immediate[t] = false;
            }
          }
          break;
        case 0x2B:  // IM_LOAD_IMMEDIATE
          if (count >= 2) {
            const uint32_t t = Be32(d) & 3;
            if (t < 2) {
              rm.im_load[t] = 0;
              rm.im_load_size[t] = Be32(d + 4) & 0xFFFF;
              rm.im_immediate[t] = true;
            }
          }
          break;
        case 0x3F:
        case 0x37:
          if (count >= 2) {
            const uint32_t addr = Be32(d) & ~3u;
            const uint32_t dwords = Be32(d + 4) & 0xFFFFF;
            if (depth < 2 && dwords && dwords < (1u << 18) && eot::mem::gpu_readable(addr, 4u * dwords)) {
              if (const uint8_t* ib = eot::mem::gpu<const uint8_t>(addr)) {
                if (SpanEnd(ib, ib + 4u * dwords) == ib + 4u * dwords) {
                  ParsePackets(st, ib, ib + 4u * dwords, depth + 1, apply_device, mask);
                }
              }
            }
          }
          break;
        case 0x5B:
          FakeOcclusionQuery(rm);
          break;
        case 0x5A:
          if (count >= 2) {
            FakeScreenExtent(Be32(d + 4));
          }
          break;
        case 0x46:
          if (count >= 1 && (Be32(d) & 0x3F) == 21) {
            FakeOcclusionQuery(rm);
          }
          break;
        default:
          break;
      }
    }
    p += 4u * (1 + count);
  }
}

bool SyncStream(StreamState& st, uint32_t device, bool apply_device, uint64_t mask[2],
                uint32_t limit = 0) {
  const uint8_t* dev = eot::mem::at<const uint8_t>(device);
  if (!dev) {
    return false;
  }
  uint32_t cur = Be32(dev + kCursor);
  if (limit && st.last && limit > st.last + 4 && limit - 4 <= cur) {
    cur = limit - 4;
  }
  if (st.last && cur == st.last) {
    return true;
  }
  const bool span_readable = st.last && cur >= st.last && cur - st.last <= (256u << 10) &&
                             eot::mem::readable(st.last + 4, cur - st.last);
  if (!span_readable) {
    if (st.last && cur != st.last) {
      if (st.regs) {
        st.regs->gap_serial = ++st.regs->serial;
      }
    }
    st.last = cur;
    return false;
  }
  if (cur > st.last) {
    if (const uint8_t* from = eot::mem::at<const uint8_t>(st.last + 4)) {
      const uint8_t* to = from + (cur - st.last);
      const uint8_t* stop = SpanEnd(from, to);
      if (stop != to) {
        st.regs->gap_serial = ++st.regs->serial;
      } else {
        ++st.regs->serial;
        ParsePackets(st, from, to, 0, apply_device, mask);
      }
    }
  }
  st.last = cur;
  return true;
}

void FlushRingConstants(uint32_t device) {
  if (!device || !eot::mem::at<const uint8_t>(device)) {
    return;
  }
  std::lock_guard<std::mutex> lock(g_stream_lock);
  StreamState& st = StreamFor(device);
  uint64_t mask[2] = {0, 0};
  SyncStream(st, device, true, mask);
  for (int f = 0; f < 2; ++f) {
    if (!mask[f]) {
      continue;
    }
    uint8_t* m = eot::mem::at<uint8_t>(device + 8 * f);
    uint64_t v;
    std::memcpy(&v, m, 8);
    v = __builtin_bswap64(__builtin_bswap64(v) | mask[f]);
    std::memcpy(m, &v, 8);
  }
}

void NoteStreamCursor(uint32_t device) {
  if (!device) {
    return;
  }
  std::lock_guard<std::mutex> lock(g_stream_lock);
  StreamState& st = StreamFor(device);
  uint64_t mask[2] = {0, 0};
  SyncStream(st, device, false, mask);
}

void SkipStreamCursor(uint32_t device) {
  if (!device) {
    return;
  }
  std::lock_guard<std::mutex> lock(g_stream_lock);
  StreamState& st = StreamFor(device);
  if (const uint8_t* dev = eot::mem::at<const uint8_t>(device)) {
    st.last = Be32(dev + kCursor);
  }
}

// --- Honest D3D Fences & Emulated VBlanks ----------------------------------

constexpr uint32_t kFenceWriteback = 10896;
constexpr uint32_t kNextFence = 10908;

struct FenceTrack {
  std::mutex m;
  std::vector<std::pair<uint32_t, uint64_t>> pending;
  uint32_t device = 0;
};

FenceTrack& GetFences() {
  static FenceTrack f;
  return f;
}

bool HonestFences() {
  return wos::native_renderer::Enabled() && wos_rt_active();
}

void UpdateFences(uint8_t* base) {
  FenceTrack& f = GetFences();
  std::lock_guard<std::mutex> lock(f.m);
  if (!f.device || f.pending.empty()) {
    return;
  }
  const uint64_t done = wos_rt_executed();
  size_t n = 0;
  uint32_t passed = 0;
  bool any = false;
  while (n < f.pending.size() && f.pending[n].second <= done) {
    passed = f.pending[n].first;
    any = true;
    ++n;
  }
  if (!any) {
    return;
  }
  f.pending.erase(f.pending.begin(), f.pending.begin() + n);
  const uint32_t writeback = LoadGuest32(base, f.device + kFenceWriteback);
  if (writeback) {
    StoreGuest32(base, writeback, passed);
  }
}

uint64_t FenceSeq(uint32_t fence) {
  FenceTrack& f = GetFences();
  std::lock_guard<std::mutex> lock(f.m);
  for (const auto& [value, seq] : f.pending) {
    if (static_cast<int32_t>(value - fence) >= 0) {
      return seq;
    }
  }
  return 0;
}

double ConfiguredVBlankHz() {
  double rate = 60.0;
  if (auto found = REX_SETTINGS().Find("ui.video_mode_refresh_rate"); found && *found) {
    const std::string text = (*found)->GetText();
    char* end = nullptr;
    const double parsed = std::strtod(text.c_str(), &end);
    if (end != text.c_str() && parsed >= 24.0 && parsed <= 240.0) {
      rate = parsed;
    }
  }
  return rate * (59.94006 / 60.0);
}

void EmulateVblanks(PPCContext& ctx, uint8_t* base, uint32_t device);

std::atomic<uint32_t> g_end_tiling_resolves{0};

}  // namespace

extern "C" void wos_regs_overlay(uint32_t device, uint8_t* image, uint32_t image_bytes, uint32_t sync) {
  if (!device || !image || image_bytes < 0x3140 || !wos::native_renderer::Enabled()) {
    return;
  }
  std::lock_guard<std::mutex> lock(g_stream_lock);
  StreamState& st = StreamFor(device);
  uint64_t mask[2] = {0, 0};
  if (sync) {
    SyncStream(st, device, false, mask, sync == 1 ? 0 : sync);
  }
  RegMirror& rm = *st.regs;
  const uint16_t tw = rm.tex_written;
  const uint32_t sw = rm.state_written;
  if (!tw && !sw) {
    return;
  }

  struct OverlayMemo {
    bool valid = false;
    uint32_t device = 0;
    uint64_t epoch = 0;
    uint64_t gap = 0;
    uint64_t serial = 0;
    uint16_t tw = 0;
    uint32_t sw = 0;
    uint64_t last_use = 0;
    uint8_t in_fetch[0x180];
    uint8_t out_fetch[0x180];
    uint16_t fetch_dirty_mask = 0;
    uint32_t in_state_raw[std::size(kStateRegs)];
    uint32_t out_state_raw[std::size(kStateRegs)];
    uint16_t dirty_state_idx[std::size(kStateRegs)];
    uint32_t dirty_state_count = 0;
    uint32_t texobj_cleared = 0;
  };
  constexpr size_t kOverlayMemoWays = 4;
  static OverlayMemo memos[kOverlayMemoWays];
  static size_t memo_mru = 0;
  static uint64_t memo_seq = 0;

  const uint64_t epoch_now = g_overlay_inputs_epoch.load(std::memory_order_relaxed);
  auto state_raw_at = [&](size_t i) -> uint32_t {
    uint32_t v;
    std::memcpy(&v, image + kStateRegs[i].offset, 4);
    return v;
  };
  auto fetch_eq24 = [](const uint8_t* a, const uint8_t* b) -> bool {
    uint64_t a0, a1, a2, b0, b1, b2;
    std::memcpy(&a0, a, 8);
    std::memcpy(&a1, a + 8, 8);
    std::memcpy(&a2, a + 16, 8);
    std::memcpy(&b0, b, 8);
    std::memcpy(&b1, b + 8, 8);
    std::memcpy(&b2, b + 16, 8);
    return a0 == b0 && a1 == b1 && a2 == b2;
  };

  for (size_t step = 0; step < kOverlayMemoWays; ++step) {
    const size_t w = (memo_mru + step) & (kOverlayMemoWays - 1);
    OverlayMemo& m = memos[w];
    if (!m.valid || m.device != device || m.epoch != epoch_now || m.gap != rm.gap_serial ||
        m.serial != rm.serial || m.tw != tw || m.sw != sw) {
      continue;
    }
    bool memo_hit = true;
    for (uint32_t tm = tw; tm; tm &= tm - 1) {
      const uint32_t slot = static_cast<uint32_t>(__builtin_ctz(tm));
      if (!fetch_eq24(m.in_fetch + 24 * slot, image + 0x480 + 24 * slot)) {
        memo_hit = false;
        break;
      }
    }
    if (memo_hit) {
      for (uint32_t sm = sw; sm; sm &= sm - 1) {
        const uint32_t i = static_cast<uint32_t>(__builtin_ctz(sm));
        if (m.in_state_raw[i] != state_raw_at(i)) {
          memo_hit = false;
          break;
        }
      }
    }
    if (memo_hit) {
      for (uint32_t fm = m.fetch_dirty_mask; fm; fm &= fm - 1) {
        const uint32_t slot = static_cast<uint32_t>(__builtin_ctz(fm));
        std::memcpy(image + 0x480 + 24 * slot, m.out_fetch + 24 * slot, 24);
      }
      for (uint32_t k = 0; k < m.dirty_state_count; ++k) {
        const uint16_t i = m.dirty_state_idx[k];
        std::memcpy(image + kStateRegs[i].offset, &m.out_state_raw[i], 4);
      }
      for (uint32_t cm = m.texobj_cleared; cm; cm &= cm - 1) {
        const uint32_t slot = static_cast<uint32_t>(__builtin_ctz(cm));
        PutBe32(image + eot::gpu::dev::kTextureObject0 + 4 * slot, 0);
      }
      m.last_use = ++memo_seq;
      memo_mru = w;
      return;
    }
  }

  size_t victim = 0;
  uint64_t oldest = UINT64_MAX;
  for (size_t w = 0; w < kOverlayMemoWays; ++w) {
    if (!memos[w].valid || memos[w].epoch != epoch_now || memos[w].device != device ||
        memos[w].gap != rm.gap_serial || memos[w].serial != rm.serial) {
      victim = w;
      break;
    }
    if (memos[w].last_use < oldest) {
      oldest = memos[w].last_use;
      victim = w;
    }
  }
  OverlayMemo& memo = memos[victim];
  memo.valid = false;
  for (uint32_t tm = tw; tm; tm &= tm - 1) {
    const uint32_t slot = static_cast<uint32_t>(__builtin_ctz(tm));
    std::memcpy(memo.in_fetch + 24 * slot, image + 0x480 + 24 * slot, 24);
  }
  for (uint32_t sm = sw; sm; sm &= sm - 1) {
    const uint32_t i = static_cast<uint32_t>(__builtin_ctz(sm));
    memo.in_state_raw[i] = state_raw_at(i);
  }
  memo.texobj_cleared = 0;
  memo.fetch_dirty_mask = 0;
  memo.dirty_state_count = 0;

  auto stream_newer = [&](uint32_t r, uint32_t n, const uint8_t* shadow, bool& inited) {
    if (!inited) {
      for (uint32_t i = 0; i < n; ++i) {
        rm.shadow_seen[r + i] = Be32(shadow + 4 * i);
      }
      inited = true;
    } else {
      bool changed = false;
      for (uint32_t i = 0; i < n; ++i) {
        const uint32_t v = Be32(shadow + 4 * i);
        if (rm.shadow_seen[r + i] != v) {
          rm.shadow_seen[r + i] = v;
          changed = true;
        }
      }
      if (changed) {
        rm.shadow_serial[r] = ++rm.serial;
      }
    }
    uint64_t ws = 0;
    for (uint32_t i = 0; i < n; ++i) {
      if (!rm.written[r + i]) {
        return false;
      }
      ws = std::max(ws, rm.write_serial[r + i]);
    }
    return ws > rm.gap_serial || ws > rm.shadow_serial[r];
  };

  for (uint32_t tm = tw; tm; tm &= tm - 1) {
    const uint32_t slot = static_cast<uint32_t>(__builtin_ctz(tm));
    const uint32_t r = 0x4800 + 6 * slot;
    uint8_t* dst = image + 0x480 + 24 * slot;
    bool inited = (rm.tex_shadow_init & (1u << slot)) != 0;
    const bool newer = stream_newer(r, 6, dst, inited);
    if (inited) rm.tex_shadow_init |= static_cast<uint16_t>(1u << slot);
    if (!newer) {
      continue;
    }
    uint32_t f[6];
    for (uint32_t i = 0; i < 6; ++i) {
      f[i] = rm.v[r + i];
    }
    bool same = true;
    for (uint32_t i = 0; i < 6 && same; ++i) {
      same = Be32(dst + 4 * i) == f[i];
    }
    if (same || !UsableTextureFetch(f)) {
      continue;
    }
    for (uint32_t i = 0; i < 6; ++i) {
      PutBe32(dst + 4 * i, f[i]);
    }
    PutBe32(image + eot::gpu::dev::kTextureObject0 + 4 * slot, 0);
    memo.texobj_cleared |= 1u << slot;
    memo.fetch_dirty_mask |= static_cast<uint16_t>(1u << slot);
  }

  for (uint32_t sm = sw; sm; sm &= sm - 1) {
    const uint32_t i = static_cast<uint32_t>(__builtin_ctz(sm));
    const StateReg& sr = kStateRegs[i];
    if (sr.offset + 4 > image_bytes) {
      continue;
    }
    bool inited = (rm.state_shadow_init & (1u << i)) != 0;
    const bool newer = stream_newer(sr.reg, 1, image + sr.offset, inited);
    if (inited) rm.state_shadow_init |= 1u << i;
    if (!newer) {
      continue;
    }
    const uint32_t v = rm.v[sr.reg];
    if (v != Be32(image + sr.offset)) {
      PutBe32(image + sr.offset, v);
    }
  }

  for (uint32_t tm = memo.fetch_dirty_mask; tm; tm &= tm - 1) {
    const uint32_t slot = static_cast<uint32_t>(__builtin_ctz(tm));
    std::memcpy(memo.out_fetch + 24 * slot, image + 0x480 + 24 * slot, 24);
  }
  for (uint32_t sm = sw; sm; sm &= sm - 1) {
    const uint32_t i = static_cast<uint32_t>(__builtin_ctz(sm));
    const uint32_t raw_out = state_raw_at(i);
    memo.out_state_raw[i] = raw_out;
    if (raw_out != memo.in_state_raw[i] && kStateRegs[i].offset + 4 <= image_bytes) {
      memo.dirty_state_idx[memo.dirty_state_count++] = static_cast<uint16_t>(i);
    }
  }
  memo.device = device;
  memo.epoch = epoch_now;
  memo.gap = rm.gap_serial;
  memo.serial = rm.serial;
  memo.tw = tw;
  memo.sw = sw;
  memo.last_use = ++memo_seq;
  memo_mru = victim;
  memo.valid = true;
}

#define WOS_NATIVE_HOOK(sub, eot)                         \
  extern "C" void __imp__##sub(PPCContext& ctx, u8* base); \
  extern "C" void sub(PPCContext& ctx, u8* base) {         \
    if (wos::native_renderer::Enabled()) {                 \
      eot(ctx, base);                                      \
    } else {                                               \
      __imp__##sub(ctx, base);                             \
    }                                                      \
  }

WOS_NATIVE_HOOK(sub_82ABE618, wos_eot_ClearF)
WOS_NATIVE_HOOK(sub_82AB8B98, wos_eot_SetViewport)
WOS_NATIVE_HOOK(sub_82AB8658, wos_eot_SetGammaRamp)
WOS_NATIVE_HOOK(sub_82AB8720, wos_eot_SetPWLGamma)
WOS_NATIVE_HOOK(sub_82AB48A8, wos_eot_CreatePixelShader)
WOS_NATIVE_HOOK(sub_82AB49B8, wos_eot_CreateVertexShader)
WOS_NATIVE_HOOK(sub_82AB4368, wos_eot_XGRegisterVertexShader)
WOS_NATIVE_HOOK(sub_82AB5048, wos_eot_UnlockResource)
WOS_NATIVE_HOOK(sub_82ABD328, wos_eot_SetTexture)
WOS_NATIVE_HOOK(sub_82AB8CC8, wos_eot_SetRenderTarget)
WOS_NATIVE_HOOK(sub_82AB9028, wos_eot_SetDepthStencilSurface)
WOS_NATIVE_HOOK(sub_82AB8540, wos_eot_SetIndices)
WOS_NATIVE_HOOK(sub_82AB8420, wos_eot_SetStreamSource)

#undef WOS_NATIVE_HOOK

extern "C" void __imp__sub_82AC8CE0(PPCContext& ctx, u8* base);
extern "C" void sub_82AC8CE0(PPCContext& ctx, u8* base) {
  if (!wos::native_renderer::Enabled()) {
    __imp__sub_82AC8CE0(ctx, base);
    return;
  }
  const uint32_t device = ctx.r3.u32;
  const uint32_t count = ctx.r5.u32;
  const uint32_t rects = ctx.r6.u32;
  uint32_t width = 0, height = 0;
  for (uint32_t i = 0; i < count && i < 64 && rects; ++i) {
    width = std::max(width, eot::mem::load<uint32_t>(rects + 16 * i + 8));
    height = std::max(height, eot::mem::load<uint32_t>(rects + 16 * i + 12));
  }
  eot::gpu::wos_tiling::Begin(device, width, height);
  eot::gpu::wos_tiling::SetClearWhole(true);
  __imp__sub_82AC8CE0(ctx, base);
  eot::gpu::wos_tiling::SetClearWhole(false);
}

extern "C" void __imp__sub_82AC9170(PPCContext& ctx, u8* base);
extern "C" void sub_82AC9170(PPCContext& ctx, u8* base) {
  if (!wos::native_renderer::Enabled()) {
    __imp__sub_82AC9170(ctx, base);
    return;
  }
  g_end_tiling_resolves.store(0, std::memory_order_relaxed);
  eot::gpu::wos_tiling::SetEndTiling(true);
  __imp__sub_82AC9170(ctx, base);
  eot::gpu::wos_tiling::SetEndTiling(false);
}

extern "C" void __imp__sub_82ABFCB0(PPCContext& ctx, u8* base);
extern "C" void sub_82ABFCB0(PPCContext& ctx, u8* base) {
  if (!wos::native_renderer::Enabled()) {
    __imp__sub_82ABFCB0(ctx, base);
    return;
  }
  if (eot::gpu::wos_tiling::InEndTiling()) {
    if (g_end_tiling_resolves.fetch_add(1, std::memory_order_relaxed) == 0) {
      ctx.r4.u64 = ctx.r4.u32 & ~0x300u;
      ctx.r5.u64 = 0;
      ctx.r7.u64 = 0;
      wos_eot_Resolve(ctx, base);
    } else {
      __imp__sub_82ABFCB0(ctx, base);
    }
    return;
  }
  wos_eot_Resolve(ctx, base);
}

extern "C" void __imp__sub_82ABECF0(PPCContext& ctx, u8* base);
extern "C" void sub_82ABECF0(PPCContext& ctx, u8* base) {
  if (!wos::native_renderer::Enabled()) {
    __imp__sub_82ABECF0(ctx, base);
    return;
  }
  const uint32_t device = ctx.r3.u32;
  FlushRingConstants(device);
  wos_eot_DrawVertices(ctx, base);
  NoteStreamCursor(device);
}

extern "C" void __imp__sub_82ABF0E0(PPCContext& ctx, u8* base);
extern "C" void sub_82ABF0E0(PPCContext& ctx, u8* base) {
  if (!wos::native_renderer::Enabled()) {
    __imp__sub_82ABF0E0(ctx, base);
    return;
  }
  const uint32_t device = ctx.r3.u32;
  FlushRingConstants(device);
  wos_eot_DrawIndexedVertices(ctx, base);
  NoteStreamCursor(device);
}

extern "C" void __imp__sub_82ABE800(PPCContext& ctx, u8* base);
extern "C" void sub_82ABE800(PPCContext& ctx, u8* base) {
  if (!wos::native_renderer::Enabled()) {
    __imp__sub_82ABE800(ctx, base);
    return;
  }
  const uint32_t device = ctx.r3.u32;
  FlushRingConstants(device);
  wos_eot_BeginVertices(ctx, base);
  SkipStreamCursor(device);
}

extern "C" void __imp__sub_82ABA950(PPCContext& ctx, u8* base);
extern "C" void sub_82ABA950(PPCContext& ctx, u8* base) {
  if (!wos::native_renderer::Enabled()) {
    __imp__sub_82ABA950(ctx, base);
    return;
  }
  const uint32_t device = ctx.r3.u32;
  FlushRingConstants(device);
  __imp__sub_82ABA950(ctx, base);
  SkipStreamCursor(device);
}

extern "C" void __imp__sub_82ABA6E0(PPCContext& ctx, u8* base);
extern "C" void sub_82ABA6E0(PPCContext& ctx, u8* base) {
  if (!wos::native_renderer::Enabled()) {
    __imp__sub_82ABA6E0(ctx, base);
    return;
  }
  const uint32_t device = ctx.r3.u32;
  __imp__sub_82ABA6E0(ctx, base);
  SkipStreamCursor(device);
}

extern "C" void __imp__sub_82AC0C10(PPCContext& ctx, u8* base);
extern "C" void sub_82AC0C10(PPCContext& ctx, u8* base) {
  if (!wos::native_renderer::Enabled()) {
    __imp__sub_82AC0C10(ctx, base);
    return;
  }
  if (HonestFences()) {
    UpdateFences(base);
  }
  ctx.r3.u64 = 0;
}

extern "C" void __imp__sub_82ABA098(PPCContext& ctx, u8* base);
extern "C" void sub_82ABA098(PPCContext& ctx, u8* base) {
  const uint32_t device = ctx.r3.u32;
  __imp__sub_82ABA098(ctx, base);
  if (!wos::native_renderer::Enabled() || !device) {
    return;
  }
  const uint32_t writeback = LoadGuest32(base, device + kFenceWriteback);
  const uint32_t fence = LoadGuest32(base, device + kNextFence) - 2;
  if (HonestFences()) {
    {
      FenceTrack& f = GetFences();
      std::lock_guard<std::mutex> lock(f.m);
      f.device = device;
      f.pending.emplace_back(fence, wos_rt_committed());
      if (f.pending.size() > 4096) {
        f.pending.erase(f.pending.begin(), f.pending.begin() + 2048);
      }
    }
    UpdateFences(base);
  } else if (writeback) {
    StoreGuest32(base, writeback, fence);
  }
}

extern "C" void __imp__sub_82ABAC10(PPCContext& ctx, u8* base);
extern "C" void sub_82ABAC10(PPCContext& ctx, u8* base) {
  if (!wos::native_renderer::Enabled()) {
    __imp__sub_82ABAC10(ctx, base);
    return;
  }
  if (HonestFences()) {
    UpdateFences(base);
    if (FenceSeq(ctx.r3.u32)) {
      wos_rt_publish();
    }
    __imp__sub_82ABAC10(ctx, base);
    return;
  }
  ctx.r3.u64 = 0;
}

extern "C" void __imp__sub_82ABA260(PPCContext& ctx, u8* base);
extern "C" void sub_82ABA260(PPCContext& ctx, u8* base) {
  if (HonestFences() && ctx.r3.u32) {
    if (const uint64_t seq = FenceSeq(ctx.r4.u32)) {
      wos_rt_publish();
      wos_rt_wait(seq);
      UpdateFences(base);
    }
  }
  __imp__sub_82ABA260(ctx, base);
}

extern "C" void __imp__sub_82ABAD58(PPCContext& ctx, u8* base);
extern "C" void sub_82ABAD58(PPCContext& ctx, u8* base) {
  if (!wos::native_renderer::Enabled()) {
    __imp__sub_82ABAD58(ctx, base);
    return;
  }
  const uint32_t device = ctx.r3.u32;
  if (device) {
    StoreGuest32(base, device + 11008, 0);
  }
}

extern "C" void sub_82AC46C8(PPCContext& ctx, u8* base);

namespace {
void EmulateVblanks(PPCContext& ctx, uint8_t* base, uint32_t device) {
  using clock = std::chrono::steady_clock;
  static clock::time_point last{};
  static double owed = 0.0;
  if (!device) {
    return;
  }
  const clock::time_point now = clock::now();
  int n = 1;
  if (last != clock::time_point{}) {
    const double hz = ConfiguredVBlankHz();
    owed += std::chrono::duration<double, std::milli>(now - last).count() / (1000.0 / hz);
    n = std::clamp(static_cast<int>(owed), 0, 8);
    owed = std::min(owed - n, 8.0);
  }
  last = now;
  if (n <= 0) {
    return;
  }
  const PPCContext saved = ctx;
  for (int i = 0; i < n; ++i) {
    ctx.r3.u64 = device;
    sub_82AC46C8(ctx, base);
    ctx = saved;
  }
}
}  // namespace

extern "C" void __imp__sub_82AC4E48(PPCContext& ctx, u8* base);
extern "C" void sub_82AC4E48(PPCContext& ctx, u8* base) {
  if (!wos::native_renderer::Enabled()) {
    __imp__sub_82AC4E48(ctx, base);
    return;
  }
  if (HonestFences()) {
    UpdateFences(base);
  }
  wos::native_renderer::RecordSwapTiming();
  EmulateVblanks(ctx, base, ctx.r3.u32);
  wos_eot_Swap(ctx, base);
}

#endif  // WOS_ENABLE_NATIVE_RENDERER
