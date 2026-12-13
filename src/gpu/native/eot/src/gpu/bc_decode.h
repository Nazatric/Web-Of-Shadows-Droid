#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>

#include <plume_render_interface_types.h>
#include <rex/types.h>

namespace eot::gpu::bc {

inline bool IsBcFormat(plume::RenderFormat f) {
  switch (f) {
    case plume::RenderFormat::BC1_UNORM:
    case plume::RenderFormat::BC1_UNORM_SRGB:
    case plume::RenderFormat::BC2_UNORM:
    case plume::RenderFormat::BC2_UNORM_SRGB:
    case plume::RenderFormat::BC3_UNORM:
    case plume::RenderFormat::BC3_UNORM_SRGB:
    case plume::RenderFormat::BC4_UNORM:
    case plume::RenderFormat::BC5_UNORM:
      return true;
    default:
      return false;
  }
}

inline plume::RenderFormat UncompressedTargetFormat(plume::RenderFormat f) {
  switch (f) {
    case plume::RenderFormat::BC1_UNORM_SRGB:
    case plume::RenderFormat::BC2_UNORM_SRGB:
    case plume::RenderFormat::BC3_UNORM_SRGB:
      return plume::RenderFormat::R8G8B8A8_UNORM_SRGB;
    case plume::RenderFormat::BC1_UNORM:
    case plume::RenderFormat::BC2_UNORM:
    case plume::RenderFormat::BC3_UNORM:
      return plume::RenderFormat::R8G8B8A8_UNORM;
    case plume::RenderFormat::BC4_UNORM:
      return plume::RenderFormat::R8_UNORM;
    case plume::RenderFormat::BC5_UNORM:
      return plume::RenderFormat::R8G8_UNORM;
    default:
      return f;
  }
}

inline u32 UncompressedBytesPerPixel(plume::RenderFormat f) {
  switch (f) {
    case plume::RenderFormat::BC4_UNORM:
      return 1;
    case plume::RenderFormat::BC5_UNORM:
      return 2;
    default:
      return 4;
  }
}

namespace detail {

inline void Unpack565(u16 c, u8 out[4]) {
  const u32 r5 = (c >> 11) & 0x1Fu;
  const u32 g6 = (c >> 5) & 0x3Fu;
  const u32 b5 = c & 0x1Fu;
  out[0] = static_cast<u8>((r5 << 3) | (r5 >> 2));
  out[1] = static_cast<u8>((g6 << 2) | (g6 >> 4));
  out[2] = static_cast<u8>((b5 << 3) | (b5 >> 2));
  out[3] = 255;
}

inline void DecodeBc1ColorBlock(const u8* blk, bool allow_transparent, u8 colors[16][4]) {
  const u16 c0 = static_cast<u16>(blk[0]) | (static_cast<u16>(blk[1]) << 8);
  const u16 c1 = static_cast<u16>(blk[2]) | (static_cast<u16>(blk[3]) << 8);
  u8 pal[4][4];
  Unpack565(c0, pal[0]);
  Unpack565(c1, pal[1]);
  if (!allow_transparent || c0 > c1) {
    for (int i = 0; i < 3; ++i) {
      pal[2][i] = static_cast<u8>((2u * pal[0][i] + pal[1][i] + 1u) / 3u);
      pal[3][i] = static_cast<u8>((pal[0][i] + 2u * pal[1][i] + 1u) / 3u);
    }
    pal[2][3] = 255;
    pal[3][3] = 255;
  } else {
    for (int i = 0; i < 3; ++i) {
      pal[2][i] = static_cast<u8>((pal[0][i] + pal[1][i]) >> 1);
      pal[3][i] = 0;
    }
    pal[2][3] = 255;
    pal[3][3] = 0;
  }
  for (int y = 0; y < 4; ++y) {
    const u8 bits = blk[4 + y];
    for (int x = 0; x < 4; ++x) {
      const u32 idx = (bits >> (2 * x)) & 0x3u;
      std::memcpy(colors[y * 4 + x], pal[idx], 4);
    }
  }
}

inline void DecodeBc4ChannelBlock(const u8* blk, u8 values[16]) {
  const u8 a0 = blk[0];
  const u8 a1 = blk[1];
  u8 pal[8];
  pal[0] = a0;
  pal[1] = a1;
  if (a0 > a1) {
    for (int i = 1; i <= 6; ++i) {
      pal[1 + i] = static_cast<u8>(((7 - i) * u32(a0) + i * u32(a1) + 3u) / 7u);
    }
  } else {
    for (int i = 1; i <= 4; ++i) {
      pal[1 + i] = static_cast<u8>(((5 - i) * u32(a0) + i * u32(a1) + 2u) / 5u);
    }
    pal[6] = 0;
    pal[7] = 255;
  }
  u64 bits = 0;
  for (int i = 0; i < 6; ++i) {
    bits |= static_cast<u64>(blk[2 + i]) << (8 * i);
  }
  for (int i = 0; i < 16; ++i) {
    values[i] = pal[(bits >> (3 * i)) & 0x7u];
  }
}

}  // namespace detail

inline void DecodeLinearSlice(plume::RenderFormat src_format, const u8* src_blocks,
                              u64 src_pitch_bytes, u32 width, u32 height, u32 bw, u32 bh,
                              u8* dst_pixels, u64 dst_pitch_bytes) {
  const u32 out_bpp = UncompressedBytesPerPixel(src_format);
  for (u32 by = 0; by < bh; ++by) {
    const u8* src_row = src_blocks + u64(by) * src_pitch_bytes;
    for (u32 bx = 0; bx < bw; ++bx) {
      const u32 px0 = bx * 4;
      const u32 py0 = by * 4;
      const u32 max_x = std::min(4u, width > px0 ? width - px0 : 0u);
      const u32 max_y = std::min(4u, height > py0 ? height - py0 : 0u);
      if (!max_x || !max_y) {
        continue;
      }
      if (src_format == plume::RenderFormat::BC4_UNORM) {
        u8 ch[16];
        detail::DecodeBc4ChannelBlock(src_row + u64(bx) * 8, ch);
        for (u32 y = 0; y < max_y; ++y) {
          u8* dst = dst_pixels + u64(py0 + y) * dst_pitch_bytes + u64(px0) * out_bpp;
          for (u32 x = 0; x < max_x; ++x) {
            dst[x] = ch[y * 4 + x];
          }
        }
      } else if (src_format == plume::RenderFormat::BC5_UNORM) {
        u8 rch[16], gch[16];
        detail::DecodeBc4ChannelBlock(src_row + u64(bx) * 16, rch);
        detail::DecodeBc4ChannelBlock(src_row + u64(bx) * 16 + 8, gch);
        for (u32 y = 0; y < max_y; ++y) {
          u8* dst = dst_pixels + u64(py0 + y) * dst_pitch_bytes + u64(px0) * out_bpp;
          for (u32 x = 0; x < max_x; ++x) {
            dst[x * 2 + 0] = rch[y * 4 + x];
            dst[x * 2 + 1] = gch[y * 4 + x];
          }
        }
      } else if (src_format == plume::RenderFormat::BC1_UNORM ||
                 src_format == plume::RenderFormat::BC1_UNORM_SRGB) {
        u8 rgba[16][4];
        detail::DecodeBc1ColorBlock(src_row + u64(bx) * 8, true, rgba);
        for (u32 y = 0; y < max_y; ++y) {
          u8* dst = dst_pixels + u64(py0 + y) * dst_pitch_bytes + u64(px0) * 4u;
          std::memcpy(dst, rgba[y * 4], max_x * 4u);
        }
      } else if (src_format == plume::RenderFormat::BC2_UNORM ||
                 src_format == plume::RenderFormat::BC2_UNORM_SRGB) {
        const u8* blk = src_row + u64(bx) * 16;
        u8 rgba[16][4];
        detail::DecodeBc1ColorBlock(blk + 8, false, rgba);
        for (u32 y = 0; y < max_y; ++y) {
          const u16 arow = static_cast<u16>(blk[2 * y]) | (static_cast<u16>(blk[2 * y + 1]) << 8);
          for (u32 x = 0; x < max_x; ++x) {
            const u8 a4 = static_cast<u8>((arow >> (4 * x)) & 0xFu);
            rgba[y * 4 + x][3] = static_cast<u8>(a4 * 17u);
          }
          u8* dst = dst_pixels + u64(py0 + y) * dst_pitch_bytes + u64(px0) * 4u;
          std::memcpy(dst, rgba[y * 4], max_x * 4u);
        }
      } else {
        const u8* blk = src_row + u64(bx) * 16;
        u8 ach[16];
        u8 rgba[16][4];
        detail::DecodeBc4ChannelBlock(blk, ach);
        detail::DecodeBc1ColorBlock(blk + 8, false, rgba);
        for (int i = 0; i < 16; ++i) {
          rgba[i][3] = ach[i];
        }
        for (u32 y = 0; y < max_y; ++y) {
          u8* dst = dst_pixels + u64(py0 + y) * dst_pitch_bytes + u64(px0) * 4u;
          std::memcpy(dst, rgba[y * 4], max_x * 4u);
        }
      }
    }
  }
}

}  // namespace eot::gpu::bc
