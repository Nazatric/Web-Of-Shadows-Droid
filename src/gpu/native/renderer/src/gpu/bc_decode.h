#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>

#include <plume_render_interface_types.h>

namespace eot::gpu::bc {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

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

inline bool IsAstcTargetFormat(plume::RenderFormat f) {
  return f == plume::RenderFormat::ASTC_4X4_UNORM ||
         f == plume::RenderFormat::ASTC_4X4_UNORM_SRGB;
}

inline bool IsEacTargetFormat(plume::RenderFormat f) {
  return f == plume::RenderFormat::ETC2_EAC_R11_UNORM ||
         f == plume::RenderFormat::ETC2_EAC_R11G11_UNORM;
}

inline bool IsHardwareCompressedTarget(plume::RenderFormat f) {
  return IsAstcTargetFormat(f) || IsEacTargetFormat(f);
}

inline plume::RenderFormat TranscodeTargetFormat(plume::RenderFormat f,
                                                 const plume::RenderDeviceCapabilities& caps) {
  // WoS port: re-enable ASTC 4x4 (8 bpp vs 32 bpp RGBA8 = 4x DRAM/L2 savings on Mali-G720) for
  // BC1/BC2/BC3 color+alpha textures after verifying bit-exact block modes, 243/243 trit packing,
  // and dual-plane weight layout against Khronos ASTC 1.3. Keep BC4/BC5 lossless (R8/R8G8) so
  // normal maps and gloss/specular masks stay exact.
  if (caps.astcCompression) {
    switch (f) {
    case plume::RenderFormat::BC1_UNORM_SRGB:
    case plume::RenderFormat::BC2_UNORM_SRGB:
    case plume::RenderFormat::BC3_UNORM_SRGB:
      return plume::RenderFormat::ASTC_4X4_UNORM_SRGB;
    case plume::RenderFormat::BC1_UNORM:
    case plume::RenderFormat::BC2_UNORM:
    case plume::RenderFormat::BC3_UNORM:
      return plume::RenderFormat::ASTC_4X4_UNORM;
    default:
      break;
    }
  }
  return UncompressedTargetFormat(f);
}

inline u32 TranscodedBytesPerBlock(plume::RenderFormat dst_format) {
  return dst_format == plume::RenderFormat::ETC2_EAC_R11_UNORM ? 8u : 16u;
}

namespace detail {

inline u8 BitRev8(u8 x) {
  x = static_cast<u8>(((x & 0xF0u) >> 4) | ((x & 0x0Fu) << 4));
  x = static_cast<u8>(((x & 0xCCu) >> 2) | ((x & 0x33u) << 2));
  return static_cast<u8>(((x & 0xAAu) >> 1) | ((x & 0x55u) << 1));
}

inline void WriteBitsAstc(u8 dst[16], u32 value, u32 bitcount, u32 bitoffset) {
  u32 mask = (1u << bitcount) - 1u;
  u32 v = value & mask;
  const u32 byte_idx = bitoffset >> 3;
  const u32 shift = bitoffset & 7u;
  v <<= shift;
  mask <<= shift;
  dst[byte_idx] = static_cast<u8>((dst[byte_idx] & ~mask) | (v & 0xFFu));
  if ((mask >> 8) != 0)
    dst[byte_idx + 1] = static_cast<u8>((dst[byte_idx + 1] & ~(mask >> 8)) | ((v >> 8) & 0xFFu));
  if ((mask >> 16) != 0)
    dst[byte_idx + 2] = static_cast<u8>((dst[byte_idx + 2] & ~(mask >> 16)) | ((v >> 16) & 0xFFu));
}

inline void EncodeAstcVoidExtent(u8 out[16], u8 r, u8 g, u8 b, u8 a) {
  static constexpr u8 kVoid[8] = {0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
  std::memcpy(out, kVoid, 8);
  out[8] = r;
  out[9] = r;
  out[10] = g;
  out[11] = g;
  out[12] = b;
  out[13] = b;
  out[14] = a;
  out[15] = a;
}

inline void PackAstc1PlaneWeightsQ4(u8 out[16], const u8 w[16]) {
  for (int k = 0; k < 4; ++k) {
    const u8 packed = static_cast<u8>((w[4 * k + 0] & 3u) | ((w[4 * k + 1] & 3u) << 2) |
                                      ((w[4 * k + 2] & 3u) << 4) | ((w[4 * k + 3] & 3u) << 6));
    out[15 - k] = BitRev8(packed);
  }
}

inline void EncodeAstc1PlaneRgbQ4(u8 out[16], u8 r0, u8 g0, u8 b0, u8 r1, u8 g1, u8 b1,
                                  const u8 w_in[16]) {
  u8 w[16];
  std::memcpy(w, w_in, 16);
  if (static_cast<u32>(r0) + g0 + b0 > static_cast<u32>(r1) + g1 + b1) {
    std::swap(r0, r1);
    std::swap(g0, g1);
    std::swap(b0, b1);
    for (int i = 0; i < 16; ++i)
      w[i] = static_cast<u8>(3u - w[i]);
  }
  std::memset(out, 0, 12);
  WriteBitsAstc(out, 0x042u, 11, 0);
  WriteBitsAstc(out, 0u, 2, 11);
  WriteBitsAstc(out, 8u, 4, 13);
  WriteBitsAstc(out, r0, 8, 17);
  WriteBitsAstc(out, r1, 8, 25);
  WriteBitsAstc(out, g0, 8, 33);
  WriteBitsAstc(out, g1, 8, 41);
  WriteBitsAstc(out, b0, 8, 49);
  WriteBitsAstc(out, b1, 8, 57);
  PackAstc1PlaneWeightsQ4(out, w);
}

inline void EncodeAstc1PlaneRgbaQ4(u8 out[16], u8 r0, u8 g0, u8 b0, u8 a0, u8 r1, u8 g1, u8 b1,
                                   u8 a1, const u8 w_in[16]) {
  u8 w[16];
  std::memcpy(w, w_in, 16);
  if (static_cast<u32>(r0) + g0 + b0 > static_cast<u32>(r1) + g1 + b1) {
    std::swap(r0, r1);
    std::swap(g0, g1);
    std::swap(b0, b1);
    std::swap(a0, a1);
    for (int i = 0; i < 16; ++i)
      w[i] = static_cast<u8>(3u - w[i]);
  }
  std::memset(out, 0, 12);
  WriteBitsAstc(out, 0x042u, 11, 0);
  WriteBitsAstc(out, 0u, 2, 11);
  WriteBitsAstc(out, 12u, 4, 13);
  WriteBitsAstc(out, r0, 8, 17);
  WriteBitsAstc(out, r1, 8, 25);
  WriteBitsAstc(out, g0, 8, 33);
  WriteBitsAstc(out, g1, 8, 41);
  WriteBitsAstc(out, b0, 8, 49);
  WriteBitsAstc(out, b1, 8, 57);
  WriteBitsAstc(out, a0, 8, 65);
  WriteBitsAstc(out, a1, 8, 73);
  PackAstc1PlaneWeightsQ4(out, w);
}

inline void EncodeAstc2PlaneRgbaQ4(u8 out[16], u8 r0, u8 g0, u8 b0, u8 a0, u8 r1, u8 g1, u8 b1,
                                   u8 a1, const u8 w_rgb_in[16], const u8 w_a[16]) {
  static constexpr u8 kPackQ48[256] = {
       0,   0,   0,  16,  16,  16,  16,  16,  32,  32,  32,  32,  32,  32,   2,   2,
       2,   2,   2,  18,  18,  18,  18,  18,  34,  34,  34,  34,  34,  34,   4,   4,
       4,   4,   4,  20,  20,  20,  20,  20,  20,  36,  36,  36,  36,  36,   6,   6,
       6,   6,   6,  22,  22,  22,  22,  22,  22,  38,  38,  38,  38,  38,  38,   8,
       8,   8,   8,   8,  24,  24,  24,  24,  24,  40,  40,  40,  40,  40,  40,  10,
      10,  10,  10,  10,  26,  26,  26,  26,  26,  42,  42,  42,  42,  42,  42,  12,
      12,  12,  12,  12,  28,  28,  28,  28,  28,  28,  44,  44,  44,  44,  44,  14,
      14,  14,  14,  14,  30,  30,  30,  30,  30,  30,  46,  46,  46,  46,  46,  46,
      47,  47,  47,  47,  47,  47,  31,  31,  31,  31,  31,  31,  15,  15,  15,  15,
      15,  45,  45,  45,  45,  45,  29,  29,  29,  29,  29,  29,  13,  13,  13,  13,
      13,  43,  43,  43,  43,  43,  43,  27,  27,  27,  27,  27,  11,  11,  11,  11,
      11,  41,  41,  41,  41,  41,  41,  25,  25,  25,  25,  25,   9,   9,   9,   9,
       9,  39,  39,  39,  39,  39,  39,  23,  23,  23,  23,  23,  23,   7,   7,   7,
       7,   7,  37,  37,  37,  37,  37,  21,  21,  21,  21,  21,  21,   5,   5,   5,
       5,   5,  35,  35,  35,  35,  35,  35,  19,  19,  19,  19,  19,   3,   3,   3,
       3,   3,  33,  33,  33,  33,  33,  33,  17,  17,  17,  17,  17,   1,   1,   1
  };
  static constexpr u8 kUnpackQ48[48] = {
       0, 255,  16, 239,  32, 223,  48, 207,  65, 190,  81, 174,  97, 158, 113, 142,
       5, 250,  21, 234,  38, 217,  54, 201,  70, 185,  86, 169, 103, 152, 119, 136,
      11, 244,  27, 228,  43, 212,  59, 196,  76, 179,  92, 163, 108, 147, 124, 131
  };
  static constexpr u8 kTrits[3][3][3][3][3] = {
      {{{{0, 1, 2}, {4, 5, 6}, {8, 9, 10}},
        {{16, 17, 18}, {20, 21, 22}, {24, 25, 26}},
        {{3, 7, 15}, {19, 23, 27}, {12, 13, 14}}},
       {{{32, 33, 34}, {36, 37, 38}, {40, 41, 42}},
        {{48, 49, 50}, {52, 53, 54}, {56, 57, 58}},
        {{35, 39, 47}, {51, 55, 59}, {44, 45, 46}}},
       {{{64, 65, 66}, {68, 69, 70}, {72, 73, 74}},
        {{80, 81, 82}, {84, 85, 86}, {88, 89, 90}},
        {{67, 71, 79}, {83, 87, 91}, {76, 77, 78}}}},
      {{{{128, 129, 130}, {132, 133, 134}, {136, 137, 138}},
        {{144, 145, 146}, {148, 149, 150}, {152, 153, 154}},
        {{131, 135, 143}, {147, 151, 155}, {140, 141, 142}}},
       {{{160, 161, 162}, {164, 165, 166}, {168, 169, 170}},
        {{176, 177, 178}, {180, 181, 182}, {184, 185, 186}},
        {{163, 167, 175}, {179, 183, 187}, {172, 173, 174}}},
       {{{192, 193, 194}, {196, 197, 198}, {200, 201, 202}},
        {{208, 209, 210}, {212, 213, 214}, {216, 217, 218}},
        {{195, 199, 207}, {211, 215, 219}, {204, 205, 206}}}},
      {{{{96, 97, 98}, {100, 101, 102}, {104, 105, 106}},
        {{112, 113, 114}, {116, 117, 118}, {120, 121, 122}},
        {{99, 103, 111}, {115, 119, 123}, {108, 109, 110}}},
       {{{224, 225, 226}, {228, 229, 230}, {232, 233, 234}},
        {{240, 241, 242}, {244, 245, 246}, {248, 249, 250}},
        {{227, 231, 239}, {243, 247, 251}, {236, 237, 238}}},
       {{{28, 29, 30}, {60, 61, 62}, {92, 93, 94}},
        {{156, 157, 158}, {188, 189, 190}, {220, 221, 222}},
        {{31, 63, 127}, {159, 191, 255}, {252, 253, 254}}}}
  };

  u8 vals[8] = {kPackQ48[r0], kPackQ48[r1], kPackQ48[g0], kPackQ48[g1],
                kPackQ48[b0], kPackQ48[b1], kPackQ48[a0], kPackQ48[a1]};
  u8 w_rgb[16];
  std::memcpy(w_rgb, w_rgb_in, 16);
  const u32 sum0 = static_cast<u32>(kUnpackQ48[vals[0]]) + kUnpackQ48[vals[2]] + kUnpackQ48[vals[4]];
  const u32 sum1 = static_cast<u32>(kUnpackQ48[vals[1]]) + kUnpackQ48[vals[3]] + kUnpackQ48[vals[5]];
  if (sum0 > sum1) {
    std::swap(vals[0], vals[1]);
    std::swap(vals[2], vals[3]);
    std::swap(vals[4], vals[5]);
    for (int i = 0; i < 16; ++i)
      w_rgb[i] = static_cast<u8>(3u - w_rgb[i]);
  }

  std::memset(out, 0, 8);
  WriteBitsAstc(out, 0x442u, 11, 0);
  WriteBitsAstc(out, 0u, 2, 11);
  WriteBitsAstc(out, 12u, 4, 13);

  static constexpr u32 kTbits[5] = {2, 2, 1, 2, 1};
  static constexpr u32 kTshift[5] = {0, 2, 4, 5, 7};
  u32 bitoff = 17;
  const u8 t0 = kTrits[vals[4] >> 4][vals[3] >> 4][vals[2] >> 4][vals[1] >> 4][vals[0] >> 4];
  for (int i = 0; i < 5; ++i) {
    const u32 pack = (vals[i] & 0xFu) | (((t0 >> kTshift[i]) & ((1u << kTbits[i]) - 1u)) << 4);
    WriteBitsAstc(out, pack, 4u + kTbits[i], bitoff);
    bitoff += 4u + kTbits[i];
  }
  const u8 t1 = kTrits[0][0][vals[7] >> 4][vals[6] >> 4][vals[5] >> 4];
  for (int j = 0; j < 3; ++j) {
    const u32 pack = (vals[5 + j] & 0xFu) | (((t1 >> kTshift[j]) & ((1u << kTbits[j]) - 1u)) << 4);
    WriteBitsAstc(out, pack, 4u + kTbits[j], bitoff);
    bitoff += 4u + kTbits[j];
  }

  WriteBitsAstc(out, 3u, 2, 62);
  for (int k = 0; k < 8; ++k) {
    const u8 packed = static_cast<u8>((w_rgb[2 * k] & 3u) | ((w_a[2 * k] & 3u) << 2) |
                                      ((w_rgb[2 * k + 1] & 3u) << 4) |
                                      ((w_a[2 * k + 1] & 3u) << 6));
    out[15 - k] = BitRev8(packed);
  }
}

inline void EncodeBc1ColorToAstc(const u8* blk, bool allow_transparent, const u8* const alphas,
                                 u8 out[16]) {
  const u16 c0 = static_cast<u16>(blk[0]) | (static_cast<u16>(blk[1]) << 8);
  const u16 c1 = static_cast<u16>(blk[2]) | (static_cast<u16>(blk[3]) << 8);
  const u32 idx = static_cast<u32>(blk[4]) | (static_cast<u32>(blk[5]) << 8) |
                  (static_cast<u32>(blk[6]) << 16) | (static_cast<u32>(blk[7]) << 24);
  u8 p0[4], p1[4];
  Unpack565(c0, p0);
  Unpack565(c1, p1);

  u8 w_rgb[16];
  bool has_transp = false;
  if (!allow_transparent || c0 > c1) {
    static constexpr u8 kMap4[4] = {0u, 3u, 1u, 2u};
    for (int i = 0; i < 16; ++i)
      w_rgb[i] = kMap4[(idx >> (2 * i)) & 3u];
  } else {
    static constexpr u8 kMap3[4] = {0u, 3u, 1u, 0u};
    for (int i = 0; i < 16; ++i) {
      const u32 code = (idx >> (2 * i)) & 3u;
      w_rgb[i] = kMap3[code];
      has_transp |= (code == 3u);
    }
  }

  if (!alphas) {
    if (!has_transp) {
      if (c0 == c1 && (idx == 0u || (!allow_transparent && idx == 0x55555555u))) {
        EncodeAstcVoidExtent(out, p0[0], p0[1], p0[2], 255);
        return;
      }
      EncodeAstc1PlaneRgbQ4(out, p0[0], p0[1], p0[2], p1[0], p1[1], p1[2], w_rgb);
      return;
    }
    u8 w_a[16];
    for (int i = 0; i < 16; ++i)
      w_a[i] = ((idx >> (2 * i)) & 3u) == 3u ? 0u : 3u;
    EncodeAstc2PlaneRgbaQ4(out, p0[0], p0[1], p0[2], 0u, p1[0], p1[1], p1[2], 255u, w_rgb, w_a);
    return;
  }

  u8 min_a = 255u, max_a = 0u;
  for (int i = 0; i < 16; ++i) {
    min_a = std::min(min_a, alphas[i]);
    max_a = std::max(max_a, alphas[i]);
  }
  if (min_a == max_a) {
    if (c0 == c1) {
      EncodeAstcVoidExtent(out, p0[0], p0[1], p0[2], min_a);
      return;
    }
    if (min_a == 255u) {
      EncodeAstc1PlaneRgbQ4(out, p0[0], p0[1], p0[2], p1[0], p1[1], p1[2], w_rgb);
      return;
    }
    EncodeAstc1PlaneRgbaQ4(out, p0[0], p0[1], p0[2], min_a, p1[0], p1[1], p1[2], min_a, w_rgb);
    return;
  }

  u8 w_a[16];
  const u32 span = max_a - min_a;
  for (int i = 0; i < 16; ++i) {
    w_a[i] = static_cast<u8>(
        std::min<u32>(3u, ((static_cast<u32>(alphas[i] - min_a) * 3u) + (span >> 1)) / span));
  }
  if (c0 == c1) {
    EncodeAstc1PlaneRgbaQ4(out, p0[0], p0[1], p0[2], min_a, p0[0], p0[1], p0[2], max_a, w_a);
    return;
  }
  EncodeAstc2PlaneRgbaQ4(out, p0[0], p0[1], p0[2], min_a, p1[0], p1[1], p1[2], max_a, w_rgb, w_a);
}

inline void EncodeEacR11Block(const u8 values_row_major[16], u8 out[8]) {
  static constexpr int kMod[16][8] = {
      {-3, -6, -9, -15, 2, 5, 8, 14},    {-3, -7, -10, -13, 2, 6, 9, 12},
      {-2, -5, -8, -13, 1, 4, 7, 12},    {-2, -4, -6, -13, 1, 3, 5, 12},
      {-3, -6, -8, -12, 2, 5, 7, 11},    {-3, -7, -9, -11, 2, 6, 8, 10},
      {-4, -7, -8, -11, 3, 6, 7, 10},    {-3, -5, -8, -11, 2, 4, 7, 10},
      {-2, -6, -8, -10, 1, 5, 7, 9},     {-2, -5, -8, -10, 1, 4, 7, 9},
      {-2, -4, -8, -10, 1, 3, 7, 9},     {-2, -5, -7, -10, 1, 4, 6, 9},
      {-3, -4, -7, -10, 2, 3, 6, 9},     {-1, -2, -3, -10, 0, 1, 2, 9},
      {-4, -6, -8, -9, 3, 5, 7, 8},      {-3, -5, -7, -9, 2, 4, 6, 8},
  };

  int targets[16];
  int vmin = 2047, vmax = 0;
  for (int i = 0; i < 16; ++i) {
    const int x = i >> 2;
    const int y = i & 3;
    const u8 v = values_row_major[y * 4 + x];
    const int t11 = (static_cast<int>(v) << 3) | (static_cast<int>(v) >> 5);
    targets[i] = t11;
    vmin = std::min(vmin, t11);
    vmax = std::max(vmax, t11);
  }
  if (vmin == vmax) {
    const u8 base = values_row_major[0];
    out[0] = base;
    out[1] = 13u;  // mul = 0, table = 13 (idx 4 -> modifier 0)
    // All 16 3-bit indices = 4 -> repeating pattern: 100 100 ... -> 0x92, 0x49, 0x24
    out[2] = 0x92u;
    out[3] = 0x49u;
    out[4] = 0x24u;
    out[5] = 0x92u;
    out[6] = 0x49u;
    out[7] = 0x24u;
    return;
  }

  static constexpr int kTables[6] = {0, 2, 4, 5, 14, 15};
  const int span = vmax - vmin;
  int best_err = 0x7FFFFFFF;
  int best_base = 0, best_mul = 1, best_tbl = 0;

  for (int tbl : kTables) {
    const int* mod = kMod[tbl];
    const int t_span = mod[7] - mod[3];
    const int mul_est = std::clamp((span + t_span * 4) / (t_span * 8), 1, 15);
    const int mul_lo = std::max(0, mul_est - 1);
    const int mul_hi = std::min(15, mul_est + 1);
    for (int mul = mul_lo; mul <= mul_hi; ++mul) {
      const int step = mul ? (mul * 8) : 1;
      const int c0 = std::clamp(((vmin - mod[3] * step) + (vmax - mod[7] * step) - 8) / 16, 0, 255);
      const int base_lo = std::max(0, c0 - 1);
      const int base_hi = std::min(255, c0 + 1);
      for (int base = base_lo; base <= base_hi; ++base) {
        const int bval = base * 8 + 4;
        int err = 0;
        for (int i = 0; i < 16; ++i) {
          const int tv = targets[i];
          int me = 0x7FFFFFFF;
          for (int m = 0; m < 8; ++m) {
            const int p = std::clamp(bval + mod[m] * step, 0, 2047);
            const int d = p - tv;
            me = std::min(me, d * d);
          }
          err += me;
          if (err >= best_err)
            break;
        }
        if (err < best_err) {
          best_err = err;
          best_base = base;
          best_mul = mul;
          best_tbl = tbl;
        }
      }
    }
  }

  const int bval = best_base * 8 + 4;
  const int step = best_mul ? (best_mul * 8) : 1;
  const int* mod = kMod[best_tbl];
  u64 idx_bits = 0;
  for (int i = 0; i < 16; ++i) {
    const int tv = targets[i];
    int me = 0x7FFFFFFF;
    int bi = 0;
    for (int m = 0; m < 8; ++m) {
      const int p = std::clamp(bval + mod[m] * step, 0, 2047);
      const int d = std::abs(p - tv);
      if (d < me) {
        me = d;
        bi = m;
      }
    }
    idx_bits = (idx_bits << 3) | static_cast<u64>(bi);
  }
  out[0] = static_cast<u8>(best_base);
  out[1] = static_cast<u8>((best_mul << 4) | best_tbl);
  for (int b = 0; b < 6; ++b)
    out[2 + b] = static_cast<u8>((idx_bits >> (40 - 8 * b)) & 0xFFu);
}

}  // namespace detail

inline void TranscodeLinearSlice(plume::RenderFormat src_format, plume::RenderFormat dst_format,
                                 const u8* src_blocks, u64 src_pitch_bytes, u32 width_blocks,
                                 u32 height_blocks, u8* dst_blocks, u64 dst_pitch_bytes) {
  const bool src_is_8b = src_format == plume::RenderFormat::BC1_UNORM ||
                         src_format == plume::RenderFormat::BC1_UNORM_SRGB ||
                         src_format == plume::RenderFormat::BC4_UNORM;
  const u32 src_bpb = src_is_8b ? 8u : 16u;
  const u32 dst_bpb = TranscodedBytesPerBlock(dst_format);

  for (u32 by = 0; by < height_blocks; ++by) {
    const u8* src_row = src_blocks + u64(by) * src_pitch_bytes;
    u8* dst_row = dst_blocks + u64(by) * dst_pitch_bytes;
    for (u32 bx = 0; bx < width_blocks; ++bx) {
      const u8* blk = src_row + u64(bx) * src_bpb;
      u8* out = dst_row + u64(bx) * dst_bpb;
      if (src_format == plume::RenderFormat::BC1_UNORM ||
          src_format == plume::RenderFormat::BC1_UNORM_SRGB) {
        detail::EncodeBc1ColorToAstc(blk, true, nullptr, out);
      } else if (src_format == plume::RenderFormat::BC2_UNORM ||
                 src_format == plume::RenderFormat::BC2_UNORM_SRGB) {
        u8 alphas[16];
        for (int y = 0; y < 4; ++y) {
          const u16 arow = static_cast<u16>(blk[2 * y]) | (static_cast<u16>(blk[2 * y + 1]) << 8);
          for (int x = 0; x < 4; ++x)
            alphas[y * 4 + x] = static_cast<u8>(((arow >> (4 * x)) & 0xFu) * 17u);
        }
        detail::EncodeBc1ColorToAstc(blk + 8, false, alphas, out);
      } else if (src_format == plume::RenderFormat::BC3_UNORM ||
                 src_format == plume::RenderFormat::BC3_UNORM_SRGB) {
        u8 alphas[16];
        detail::DecodeBc4ChannelBlock(blk, alphas);
        detail::EncodeBc1ColorToAstc(blk + 8, false, alphas, out);
      } else if (src_format == plume::RenderFormat::BC4_UNORM) {
        u8 vals[16];
        detail::DecodeBc4ChannelBlock(blk, vals);
        detail::EncodeEacR11Block(vals, out);
      } else {
        u8 ch0[16], ch1[16];
        detail::DecodeBc4ChannelBlock(blk, ch0);
        detail::DecodeBc4ChannelBlock(blk + 8, ch1);
        detail::EncodeEacR11Block(ch0, out);
        detail::EncodeEacR11Block(ch1, out + 8);
      }
    }
  }
}

}  // namespace eot::gpu::bc
