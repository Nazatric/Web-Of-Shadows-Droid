// Unit tests for the direct BC1/2/3/4/5 decoder and packed mip-tail placement.
// Runs with the standard library, Plume's type header and (when the SDK is checked out) the real
// SDK GetPackedMipOffset.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "gpu/bc_decode.h"

#ifdef WOS_TEST_WITH_REX_SDK
#include <rex/xenos/texture.h>
#endif

namespace {

using namespace eot::gpu::bc;
using std::uint8_t;
using std::uint16_t;
using std::uint32_t;
using std::uint64_t;

int g_failures = 0;

void Check(bool condition, const char* what) {
  if (!condition) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}

uint16_t Pack565(uint32_t r5, uint32_t g6, uint32_t b5) {
  return static_cast<uint16_t>((r5 << 11) | (g6 << 5) | b5);
}

void Expand565(uint16_t c, uint8_t out[3]) {
  const uint32_t r = (c >> 11) & 0x1F;
  const uint32_t g = (c >> 5) & 0x3F;
  const uint32_t b = c & 0x1F;
  out[0] = static_cast<uint8_t>((r << 3) | (r >> 2));
  out[1] = static_cast<uint8_t>((g << 2) | (g >> 4));
  out[2] = static_cast<uint8_t>((b << 3) | (b >> 2));
}

void RefColorBlock(const uint8_t* blk, bool allow_transparent, uint8_t out[16][4]) {
  const uint16_t c0 = static_cast<uint16_t>(blk[0] | (blk[1] << 8));
  const uint16_t c1 = static_cast<uint16_t>(blk[2] | (blk[3] << 8));
  uint8_t pal[4][4] = {};
  Expand565(c0, pal[0]);
  Expand565(c1, pal[1]);
  pal[0][3] = 255;
  pal[1][3] = 255;
  if (!allow_transparent || c0 > c1) {
    for (int c = 0; c < 3; ++c) {
      pal[2][c] = static_cast<uint8_t>((2 * int(pal[0][c]) + int(pal[1][c]) + 1) / 3);
      pal[3][c] = static_cast<uint8_t>((int(pal[0][c]) + 2 * int(pal[1][c]) + 1) / 3);
    }
    pal[2][3] = 255;
    pal[3][3] = 255;
  } else {
    for (int c = 0; c < 3; ++c) {
      pal[2][c] = static_cast<uint8_t>((int(pal[0][c]) + int(pal[1][c])) >> 1);
      pal[3][c] = 0;
    }
    pal[2][3] = 255;
    pal[3][3] = 0;
  }
  for (int y = 0; y < 4; ++y) {
    for (int x = 0; x < 4; ++x) {
      const uint32_t idx = (blk[4 + y] >> (2 * x)) & 3;
      std::memcpy(out[y * 4 + x], pal[idx], 4);
    }
  }
}

void RefChannelBlock(const uint8_t* blk, uint8_t out[16]) {
  const int a0 = blk[0];
  const int a1 = blk[1];
  uint8_t pal[8] = {};
  pal[0] = static_cast<uint8_t>(a0);
  pal[1] = static_cast<uint8_t>(a1);
  if (a0 > a1) {
    for (int k = 1; k <= 6; ++k) {
      const int v = (7 - k) * a0 + k * a1;
      pal[1 + k] = static_cast<uint8_t>((v + 3) / 7);
    }
  } else {
    for (int k = 1; k <= 4; ++k) {
      const int v = (5 - k) * a0 + k * a1;
      pal[1 + k] = static_cast<uint8_t>((v + 2) / 5);
    }
    pal[6] = 0;
    pal[7] = 255;
  }
  uint64_t bits = 0;
  for (int i = 0; i < 6; ++i)
    bits |= static_cast<uint64_t>(blk[2 + i]) << (8 * i);
  for (int i = 0; i < 16; ++i)
    out[i] = pal[(bits >> (3 * i)) & 7];
}

void RefBc2Block(const uint8_t* blk, uint8_t out[16][4]) {
  RefColorBlock(blk + 8, false, out);
  for (int y = 0; y < 4; ++y) {
    const uint32_t row = static_cast<uint32_t>(blk[2 * y]) |
                         (static_cast<uint32_t>(blk[2 * y + 1]) << 8);
    for (int x = 0; x < 4; ++x)
      out[y * 4 + x][3] = static_cast<uint8_t>(((row >> (4 * x)) & 0xF) * 17);
  }
}

void RefBc3Block(const uint8_t* blk, uint8_t out[16][4]) {
  RefColorBlock(blk + 8, false, out);
  uint8_t alpha[16];
  RefChannelBlock(blk, alpha);
  for (int i = 0; i < 16; ++i)
    out[i][3] = alpha[i];
}

void PutColorBlock(uint8_t* blk, uint16_t c0, uint16_t c1, const uint8_t rows[4]) {
  blk[0] = static_cast<uint8_t>(c0 & 0xFF);
  blk[1] = static_cast<uint8_t>(c0 >> 8);
  blk[2] = static_cast<uint8_t>(c1 & 0xFF);
  blk[3] = static_cast<uint8_t>(c1 >> 8);
  std::memcpy(blk + 4, rows, 4);
}

void PutChannelBlock(uint8_t* blk, uint8_t a0, uint8_t a1, const uint8_t indices[6]) {
  blk[0] = a0;
  blk[1] = a1;
  std::memcpy(blk + 2, indices, 6);
}

bool CompareRgba(const uint8_t* got, const uint8_t ref[16][4], const char* name) {
  for (int i = 0; i < 16; ++i)
    for (int c = 0; c < 4; ++c)
      if (got[i * 4 + c] != ref[i][c]) {
        std::fprintf(stderr, "FAIL: %s texel %d channel %d: got %u expected %u\n", name,
                     i, c, got[i * 4 + c], ref[i][c]);
        return false;
      }
  return true;
}

void TestTargetMappings() {
  plume::RenderDeviceCapabilities caps_no_astc{};
  caps_no_astc.bcCompression = false;
  caps_no_astc.astcCompression = false;
  caps_no_astc.etc2Compression = true;

  plume::RenderDeviceCapabilities caps_astc{};
  caps_astc.bcCompression = false;
  caps_astc.astcCompression = true;
  caps_astc.etc2Compression = true;

  struct Case {
    plume::RenderFormat src;
    plume::RenderFormat dst_no_astc;
    plume::RenderFormat dst_astc;
    uint32_t bpp;
  };
  const Case cases[] = {
      {plume::RenderFormat::BC1_UNORM, plume::RenderFormat::R8G8B8A8_UNORM,
       plume::RenderFormat::ASTC_4X4_UNORM, 4},
      {plume::RenderFormat::BC1_UNORM_SRGB, plume::RenderFormat::R8G8B8A8_UNORM_SRGB,
       plume::RenderFormat::ASTC_4X4_UNORM_SRGB, 4},
      {plume::RenderFormat::BC2_UNORM, plume::RenderFormat::R8G8B8A8_UNORM,
       plume::RenderFormat::ASTC_4X4_UNORM, 4},
      {plume::RenderFormat::BC2_UNORM_SRGB, plume::RenderFormat::R8G8B8A8_UNORM_SRGB,
       plume::RenderFormat::ASTC_4X4_UNORM_SRGB, 4},
      {plume::RenderFormat::BC3_UNORM, plume::RenderFormat::R8G8B8A8_UNORM,
       plume::RenderFormat::ASTC_4X4_UNORM, 4},
      {plume::RenderFormat::BC3_UNORM_SRGB, plume::RenderFormat::R8G8B8A8_UNORM_SRGB,
       plume::RenderFormat::ASTC_4X4_UNORM_SRGB, 4},
      {plume::RenderFormat::BC4_UNORM, plume::RenderFormat::R8_UNORM,
       plume::RenderFormat::R8_UNORM, 1},
      {plume::RenderFormat::BC5_UNORM, plume::RenderFormat::R8G8_UNORM,
       plume::RenderFormat::R8G8_UNORM, 2},
  };
  for (const Case& c : cases) {
    Check(IsBcFormat(c.src), "BC format recognised");
    Check(TranscodeTargetFormat(c.src, caps_no_astc) == c.dst_no_astc,
          "TranscodeTargetFormat falls back to exact uncompressed format without ASTC");
    Check(TranscodeTargetFormat(c.src, caps_astc) == c.dst_astc,
          "TranscodeTargetFormat uses ASTC 4x4 for BC1/2/3 and keeps BC4/5 lossless");
    Check(UncompressedTargetFormat(c.src) == c.dst_no_astc, "uncompressed target mapping");
    Check(!IsHardwareCompressedTarget(c.dst_no_astc), "decoded destination is uncompressed");
    Check(UncompressedBytesPerPixel(c.src) == c.bpp, "uncompressed bytes per pixel");
  }
}

void TestAstc4x4Transcode() {
  auto read_bits = [](const uint8_t b[16], int off, int n) -> uint32_t {
    uint32_t v = 0;
    for (int i = 0; i < n; ++i) {
      const int p = off + i;
      v |= ((b[p >> 3] >> (p & 7)) & 1u) << i;
    }
    return v;
  };
  auto bitrev8 = [](uint8_t x) -> uint8_t {
    x = static_cast<uint8_t>(((x & 0xF0u) >> 4) | ((x & 0x0Fu) << 4));
    x = static_cast<uint8_t>(((x & 0xCCu) >> 2) | ((x & 0x33u) << 2));
    return static_cast<uint8_t>(((x & 0xAAu) >> 1) | ((x & 0x55u) << 1));
  };

  // Void-extent solid BC1 block
  uint8_t flat[8], astc[16], ref[16][4];
  const uint8_t zeros[4] = {0, 0, 0, 0};
  PutColorBlock(flat, Pack565(31, 0, 0), Pack565(31, 0, 0), zeros);
  TranscodeLinearSlice(plume::RenderFormat::BC1_UNORM, plume::RenderFormat::ASTC_4X4_UNORM,
                       flat, 8, 1, 1, astc, 16);
  Check((read_bits(astc, 0, 11) & 0x1FFu) == 0x1FCu && astc[9] == 255 && astc[11] == 0 &&
            astc[13] == 0 && astc[15] == 255,
        "BC1 solid block encodes exact ASTC void-extent");

  // 1-plane RGB Q4 BC1 opaque round-trip (max error <= 1 per channel)
  uint8_t bc1[8];
  const uint8_t rows[4] = {0xE4, 0x1B, 0x4E, 0xB1};
  PutColorBlock(bc1, Pack565(31, 0, 0), Pack565(0, 0, 31), rows);
  RefColorBlock(bc1, true, ref);
  TranscodeLinearSlice(plume::RenderFormat::BC1_UNORM, plume::RenderFormat::ASTC_4X4_UNORM,
                       bc1, 8, 1, 1, astc, 16);
  Check(read_bits(astc, 0, 11) == 0x042u && read_bits(astc, 11, 2) == 0u &&
            read_bits(astc, 13, 4) == 8u,
        "BC1 opaque block header is 4x4 1-plane LDR RGB Q4");
  const int r0 = int(read_bits(astc, 17, 8)), r1 = int(read_bits(astc, 25, 8));
  const int g0 = int(read_bits(astc, 33, 8)), g1 = int(read_bits(astc, 41, 8));
  const int b0 = int(read_bits(astc, 49, 8)), b1 = int(read_bits(astc, 57, 8));
  uint8_t wb[4];
  for (int k = 0; k < 4; ++k)
    wb[k] = bitrev8(astc[15 - k]);
  static constexpr int kWq[4] = {0, 21, 43, 64};
  int max_err = 0;
  for (int i = 0; i < 16; ++i) {
    const int w = kWq[(wb[i >> 2] >> (2 * (i & 3))) & 3];
    const int r = (r0 * (64 - w) + r1 * w + 32) >> 6;
    const int g = (g0 * (64 - w) + g1 * w + 32) >> 6;
    const int b = (b0 * (64 - w) + b1 * w + 32) >> 6;
    max_err = std::max({max_err, std::abs(r - int(ref[i][0])),
                        std::abs(g - int(ref[i][1])), std::abs(b - int(ref[i][2]))});
  }
  Check(max_err <= 1, "BC1 opaque ASTC 4x4 round-trip error <= 1/255");

  // 2-plane RGBA Q4 BC3 varying alpha header check (dual-plane, CEM=12, CCS=3 alpha)
  uint8_t bc3[16];
  const uint8_t aidx[6] = {0x92, 0x49, 0x24, 0x92, 0x49, 0x24};
  PutChannelBlock(bc3, 240, 20, aidx);
  PutColorBlock(bc3 + 8, Pack565(31, 63, 0), Pack565(0, 0, 31), rows);
  TranscodeLinearSlice(plume::RenderFormat::BC3_UNORM, plume::RenderFormat::ASTC_4X4_UNORM,
                       bc3, 16, 1, 1, astc, 16);
  Check(read_bits(astc, 0, 11) == 0x442u && read_bits(astc, 11, 2) == 0u &&
            read_bits(astc, 13, 4) == 12u && read_bits(astc, 62, 2) == 3u,
        "BC3 varying-alpha block header is 4x4 2-plane LDR RGBA CCS=alpha");
}

void TestBc1() {
  uint8_t block[8];
  const uint8_t rows[4] = {0xE4, 0x1B, 0x4E, 0xB1};
  PutColorBlock(block, Pack565(31, 0, 0), Pack565(0, 0, 31), rows);
  uint8_t ref[16][4];
  RefColorBlock(block, true, ref);
  uint8_t out[64] = {};
  DecodeLinearSlice(plume::RenderFormat::BC1_UNORM, block, 8, 4, 4, 1, 1, out, 16);
  Check(CompareRgba(out, ref, "BC1 opaque"), "BC1 opaque block decodes");

  uint8_t srgb[64] = {};
  DecodeLinearSlice(plume::RenderFormat::BC1_UNORM_SRGB, block, 8, 4, 4, 1, 1, srgb, 16);
  Check(std::memcmp(out, srgb, sizeof(out)) == 0, "BC1 sRGB decodes identical texels");

  // c0 <= c1 selects the punch-through palette: index 3 is transparent black.
  PutColorBlock(block, Pack565(0, 63, 0), Pack565(31, 0, 0), rows);
  RefColorBlock(block, true, ref);
  std::memset(out, 0x5A, sizeof(out));
  DecodeLinearSlice(plume::RenderFormat::BC1_UNORM, block, 8, 4, 4, 1, 1, out, 16);
  Check(CompareRgba(out, ref, "BC1 punch-through"), "BC1 punch-through block decodes");
  int transparent = 0;
  for (int i = 0; i < 16; ++i)
    transparent += out[i * 4 + 3] == 0;
  Check(transparent == 4, "BC1 transparent index writes zero alpha");
}

void TestBc2() {
  uint8_t block[16] = {};
  const uint8_t alpha_rows[8] = {0x10, 0x32, 0x54, 0x76, 0x98, 0xBA, 0xDC, 0xFE};
  std::memcpy(block, alpha_rows, 8);
  const uint8_t rows[4] = {0x1B, 0xE4, 0x4E, 0xB1};
  PutColorBlock(block + 8, Pack565(0, 63, 0), Pack565(31, 0, 0), rows);
  uint8_t ref[16][4];
  RefBc2Block(block, ref);
  uint8_t out[64] = {};
  DecodeLinearSlice(plume::RenderFormat::BC2_UNORM, block, 16, 4, 4, 1, 1, out, 16);
  Check(CompareRgba(out, ref, "BC2"), "BC2 explicit-alpha block decodes");
  Check(out[3] == 0 && out[4 * 1 + 3] == 17 && out[4 * 15 + 3] == 255,
        "BC2 alpha nibble expansion 4-bit * 17");
}

void TestBc3() {
  uint8_t block[16] = {};
  const uint8_t alpha_idx[6] = {0xE4, 0x1B, 0x4E, 0xB1, 0x8D, 0x72};
  PutChannelBlock(block, 200, 50, alpha_idx);
  const uint8_t rows[4] = {0xE4, 0x1B, 0x4E, 0xB1};
  PutColorBlock(block + 8, Pack565(0, 0, 31), Pack565(31, 63, 0), rows);
  uint8_t ref[16][4];
  RefBc3Block(block, ref);
  uint8_t out[64] = {};
  DecodeLinearSlice(plume::RenderFormat::BC3_UNORM, block, 16, 4, 4, 1, 1, out, 16);
  Check(CompareRgba(out, ref, "BC3"), "BC3 interpolated-alpha block decodes");
}

void TestBc4() {
  uint8_t block[8];
  const uint8_t idx_a[6] = {0xE4, 0x1B, 0x4E, 0xB1, 0x8D, 0x72};
  uint8_t ref[16];
  uint8_t out[16] = {};
  PutChannelBlock(block, 240, 15, idx_a);
  RefChannelBlock(block, ref);
  DecodeLinearSlice(plume::RenderFormat::BC4_UNORM, block, 8, 4, 4, 1, 1, out, 4);
  Check(std::memcmp(out, ref, 16) == 0, "BC4 a0>a1 block decodes");

  const uint8_t idx_b[6] = {0x39, 0xC6, 0x93, 0x6C, 0xF0, 0x0F};
  PutChannelBlock(block, 20, 200, idx_b);
  RefChannelBlock(block, ref);
  std::memset(out, 0xCC, sizeof(out));
  DecodeLinearSlice(plume::RenderFormat::BC4_UNORM, block, 8, 4, 4, 1, 1, out, 4);
  Check(std::memcmp(out, ref, 16) == 0, "BC4 a0<=a1 block decodes including 0 and 255");
  // Index 0 of the 6-bit values in idx_b[0] is 1, so values[0] is a1; check endpoint bytes.
  uint8_t b0_ref[16];
  PutChannelBlock(block, 255, 255, idx_b);
  RefChannelBlock(block, b0_ref);
  Check(b0_ref[0] == 255, "BC4 reference endpoint sanity");
}

void TestBc5() {
  uint8_t block[16];
  const uint8_t idx_r[6] = {0xE4, 0x1B, 0x4E, 0xB1, 0x8D, 0x72};
  const uint8_t idx_g[6] = {0x39, 0xC6, 0x93, 0x6C, 0xF0, 0x0F};
  PutChannelBlock(block, 240, 15, idx_r);
  PutChannelBlock(block + 8, 20, 200, idx_g);
  uint8_t rch[16], gch[16];
  RefChannelBlock(block, rch);
  RefChannelBlock(block + 8, gch);
  uint8_t out[32] = {};
  DecodeLinearSlice(plume::RenderFormat::BC5_UNORM, block, 16, 4, 4, 1, 1, out, 8);
  for (int i = 0; i < 16; ++i) {
    Check(out[i * 2 + 0] == rch[i] && out[i * 2 + 1] == gch[i], "BC5 RG texel");
    if (out[i * 2 + 0] != rch[i] || out[i * 2 + 1] != gch[i])
      break;
  }
}

void TestOddDimensions() {
  // 7x5 BC1: 2x2 blocks, clipped last row and column, padded destination pitch untouched.
  uint8_t blocks[4 * 8];
  const uint8_t rows[4] = {0xE4, 0x1B, 0x4E, 0xB1};
  const uint16_t colors[4][2] = {
      {Pack565(31, 0, 0), Pack565(0, 63, 0)},
      {Pack565(0, 0, 31), Pack565(31, 63, 0)},
      {Pack565(31, 0, 31), Pack565(0, 63, 63)},
      {Pack565(31, 63, 31), Pack565(0, 0, 0)},
  };
  uint8_t ref[4][16][4];
  for (int b = 0; b < 4; ++b) {
    PutColorBlock(blocks + b * 8, colors[b][0], colors[b][1], rows);
    RefColorBlock(blocks + b * 8, true, ref[b]);
  }
  const uint32_t width = 7, height = 5, pitch = width * 4 + 8;
  uint8_t out[5 * 40];
  std::memset(out, 0xCC, sizeof(out));
  DecodeLinearSlice(plume::RenderFormat::BC1_UNORM, blocks, 16, width, height, 2, 2, out, pitch);
  for (uint32_t y = 0; y < height; ++y) {
    for (uint32_t x = 0; x < width; ++x) {
      const int b = int(y / 4) * 2 + int(x / 4);
      const int li = int(y % 4) * 4 + int(x % 4);
      const uint8_t* got = out + y * pitch + x * 4;
      Check(std::memcmp(got, ref[b][li], 4) == 0, "odd 7x5 BC1 texel");
    }
    for (uint32_t p = width * 4; p < pitch; ++p)
      Check(out[y * pitch + p] == 0xCC, "odd-size row padding untouched");
  }

  // 5x3 BC4: one block row, two blocks; widths beyond 5 clipped.
  uint8_t b4[16];
  PutChannelBlock(b4, 200, 40, rows);
  PutChannelBlock(b4 + 8, 10, 250, rows);
  uint8_t r0[16], r1[16];
  RefChannelBlock(b4, r0);
  RefChannelBlock(b4 + 8, r1);
  const uint32_t b4_pitch = 9;
  uint8_t b4out[3 * 9];
  std::memset(b4out, 0xCC, sizeof(b4out));
  DecodeLinearSlice(plume::RenderFormat::BC4_UNORM, b4, 16, 5, 3, 2, 1, b4out, b4_pitch);
  for (uint32_t y = 0; y < 3; ++y) {
    for (uint32_t x = 0; x < 5; ++x) {
      const uint8_t expected = x < 4 ? r0[y * 4 + x] : r1[y * 4 + (x - 4)];
      Check(b4out[y * b4_pitch + x] == expected, "odd 5x3 BC4 texel");
    }
    for (uint32_t p = 5; p < b4_pitch; ++p)
      Check(b4out[y * b4_pitch + p] == 0xCC, "odd BC4 row padding untouched");
  }
}

struct PackedOffset {
  uint32_t x, y, z;
};

uint32_t Log2Ceil(uint32_t v) {
  if (v <= 1)
    return 0;
  uint32_t r = 0;
  --v;
  while (v) {
    ++r;
    v >>= 1;
  }
  return r;
}

// Independent implementation of the publicly documented Xenos packed mip-tail placement.
PackedOffset RefPackedOffset(uint32_t width, uint32_t height, uint32_t depth, uint32_t block_w,
                             uint32_t block_h, uint32_t mip) {
  const uint32_t log2_w = Log2Ceil(width);
  const uint32_t log2_h = Log2Ceil(height);
  const uint32_t log2_size = std::min(log2_w, log2_h);
  if (log2_size > 4 + mip)
    return {0, 0, 0};
  const uint32_t base = log2_size > 4 ? log2_size - 4 : 0;
  const uint32_t packed = mip - base;
  uint32_t x = 0, y = 0, z = 0;
  if (packed < 3) {
    if (log2_w > log2_h)
      y = 16 >> packed;
    else
      x = 16 >> packed;
  } else {
    uint32_t offset;
    if (log2_w > log2_h) {
      offset = (1u << (log2_w - base)) >> (packed - 2);
      x = offset;
    } else {
      offset = (1u << (log2_h - base)) >> (packed - 2);
      y = offset;
    }
    if (offset < 4) {
      const uint32_t log2_depth = Log2Ceil(depth);
      z = log2_depth > 1 + packed ? (log2_depth - packed) * 4 : 4;
    }
  }
  return {x / block_w, y / block_h, z};
}

void TestPackedMipOffsets() {
  // 2D 1024x2048 DXT1 (fmt 18), levels 6..10 from LOGS/..._005.log [packed].
  const PackedOffset fmt18[5] = {{4, 0, 0}, {2, 0, 0}, {1, 0, 0}, {0, 4, 0}, {0, 2, 0}};
  for (uint32_t i = 0; i < 5; ++i) {
    const PackedOffset got = RefPackedOffset(1024, 2048, 1, 4, 4, 6 + i);
    Check(got.x == fmt18[i].x && got.y == fmt18[i].y && got.z == fmt18[i].z,
          "reference packed placement 1024x2048 fmt18");
#ifdef WOS_TEST_WITH_REX_SDK
    uint32_t x = 0, y = 0, z = 0;
    rex::xenos::GetPackedMipOffset(1024, 2048, 1, rex::xenos::TextureFormat::k_DXT1, 6 + i, x, y,
                                   z);
    Check(x == fmt18[i].x && y == fmt18[i].y && z == fmt18[i].z,
          "SDK GetPackedMipOffset 1024x2048 fmt18");
#endif
  }

  // Cube 128x128 DXT4_5 (fmt 20), levels 3..7 from the same log.
  const PackedOffset cube[5] = {{4, 0, 0}, {2, 0, 0}, {1, 0, 0}, {0, 2, 0}, {0, 1, 0}};
  for (uint32_t i = 0; i < 5; ++i) {
    const PackedOffset got = RefPackedOffset(128, 128, 1, 4, 4, 3 + i);
    Check(got.x == cube[i].x && got.y == cube[i].y && got.z == cube[i].z,
          "reference packed placement 128x128 cube");
#ifdef WOS_TEST_WITH_REX_SDK
    uint32_t x = 0, y = 0, z = 0;
    rex::xenos::GetPackedMipOffset(128, 128, 1, rex::xenos::TextureFormat::k_DXT4_5, 3 + i, x, y,
                                   z);
    Check(x == cube[i].x && y == cube[i].y && z == cube[i].z,
          "SDK GetPackedMipOffset 128x128 cube");
#endif
  }

  // Decode every packed level from its offset inside one 32x32-block shared tile.
  constexpr uint32_t kTileBlocks = 32;
  constexpr uint32_t kBlockBytes = 16;
  std::vector<uint8_t> tile(kTileBlocks * kTileBlocks * kBlockBytes, 0);
  const uint16_t level_colors[5] = {
      Pack565(31, 0, 0), Pack565(0, 63, 0), Pack565(0, 0, 31), Pack565(31, 63, 0),
      Pack565(31, 63, 31)};
  const uint32_t tile_pitch = kTileBlocks * kBlockBytes;
  for (uint32_t i = 0; i < 5; ++i) {
    const uint32_t mip = 3 + i;
    const uint32_t level_dim = std::max(1u, 128u >> mip);
    const uint32_t bw = std::max(1u, (level_dim + 3) / 4);
    const uint32_t bh = bw;
    for (uint32_t by = 0; by < bh; ++by) {
      for (uint32_t bx = 0; bx < bw; ++bx) {
        uint8_t* blk = tile.data() + ((cube[i].y + by) * kTileBlocks + (cube[i].x + bx)) *
                                        kBlockBytes;
        blk[0] = 255;  // BC3 alpha endpoints opaque, all indices zero
        blk[1] = 255;
        const uint8_t zero_rows[4] = {0, 0, 0, 0};
        PutColorBlock(blk + 8, level_colors[i], level_colors[i], zero_rows);
      }
    }
    uint8_t rgb[3];
    Expand565(level_colors[i], rgb);
    std::vector<uint8_t> out(level_dim * level_dim * 4, 0xCC);
    const uint8_t* src = tile.data() + (cube[i].y * kTileBlocks + cube[i].x) * kBlockBytes;
    DecodeLinearSlice(plume::RenderFormat::BC3_UNORM, src, tile_pitch, level_dim, level_dim, bw,
                      bh, out.data(), level_dim * 4);
    bool all_match = true;
    for (uint32_t p = 0; p < level_dim * level_dim; ++p) {
      all_match &= out[p * 4 + 0] == rgb[0] && out[p * 4 + 1] == rgb[1] &&
                   out[p * 4 + 2] == rgb[2] && out[p * 4 + 3] == 255;
    }
    Check(all_match, "packed cube tail level decodes from its shared tile offset");
  }
}

}  // namespace

int main() {
  TestTargetMappings();
  TestAstc4x4Transcode();
  TestBc1();
  TestBc2();
  TestBc3();
  TestBc4();
  TestBc5();
  TestOddDimensions();
  TestPackedMipOffsets();
  if (g_failures) {
    std::fprintf(stderr, "%d texture BC test(s) failed\n", g_failures);
    return 1;
  }
  std::printf("wos_texture_bc_test: all checks passed\n");
  return 0;
}
