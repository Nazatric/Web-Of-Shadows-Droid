// Tests for drop-in TexMod `.tpf` archive parsing, image decoding (DDS/PNG/TGA/BMP) and live
// mod toggling through the shared `mods/` scanner.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include <zlib.h>

#include "wos/tex_mods.h"
#include "wos/tpf_loader.h"

#ifndef WOS_SOURCE_DIR
#define WOS_SOURCE_DIR "."
#endif

namespace {

int g_failures = 0;

void Check(bool condition, const char* what) {
  if (!condition) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}

void PutU16(std::vector<uint8_t>& out, uint16_t v) {
  out.push_back(static_cast<uint8_t>(v & 0xFF));
  out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}
void PutU32(std::vector<uint8_t>& out, uint32_t v) {
  out.push_back(static_cast<uint8_t>(v & 0xFF));
  out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
  out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
  out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}
void PutU32BE(std::vector<uint8_t>& out, uint32_t v) {
  out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
  out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
  out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
  out.push_back(static_cast<uint8_t>(v & 0xFF));
}
void PutU16BE(std::vector<uint8_t>& out, uint16_t v) {
  out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
  out.push_back(static_cast<uint8_t>(v & 0xFF));
}
void SetU32(std::vector<uint8_t>& out, size_t off, uint32_t v) {
  out[off] = static_cast<uint8_t>(v & 0xFF);
  out[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
  out[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFF);
  out[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

uint32_t StandardCrc(const uint8_t* data, size_t size) {
  uLong c = crc32(0L, Z_NULL, 0);
  c = crc32(c, data, static_cast<uInt>(size));
  return static_cast<uint32_t>(c);
}

void WriteFile(const std::filesystem::path& path, const std::vector<uint8_t>& bytes) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
}

// --- Synthetic PNG (RGBA8, filter 0) -------------------------------------------------
void AppendPngChunk(std::vector<uint8_t>& out, const char type[4],
                    const std::vector<uint8_t>& data) {
  PutU32BE(out, static_cast<uint32_t>(data.size()));
  const size_t crc_start = out.size();
  out.insert(out.end(), type, type + 4);
  out.insert(out.end(), data.begin(), data.end());
  PutU32BE(out, StandardCrc(out.data() + crc_start, 4 + data.size()));
}

std::vector<uint8_t> MakePng(uint32_t w, uint32_t h,
                             const std::vector<uint8_t>& rgba) {
  std::vector<uint8_t> raw;
  raw.reserve((w * 4 + 1) * h);
  for (uint32_t y = 0; y < h; ++y) {
    raw.push_back(0);  // filter None
    const uint8_t* row = rgba.data() + static_cast<size_t>(y) * w * 4;
    raw.insert(raw.end(), row, row + w * 4);
  }
  uLongf comp_len = compressBound(static_cast<uLong>(raw.size()));
  std::vector<uint8_t> comp(comp_len);
  compress2(comp.data(), &comp_len, raw.data(), static_cast<uLong>(raw.size()), 9);
  comp.resize(comp_len);

  std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  std::vector<uint8_t> ihdr;
  PutU32BE(ihdr, w);
  PutU32BE(ihdr, h);
  ihdr.insert(ihdr.end(), {8, 6, 0, 0, 0});  // 8-bit RGBA
  AppendPngChunk(png, "IHDR", ihdr);
  AppendPngChunk(png, "IDAT", comp);
  AppendPngChunk(png, "IEND", {});
  return png;
}

std::vector<uint8_t> SolidPng(uint32_t w, uint32_t h, uint8_t r, uint8_t g, uint8_t b,
                              uint8_t a) {
  std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4);
  for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
    rgba[i] = r;
    rgba[i + 1] = g;
    rgba[i + 2] = b;
    rgba[i + 3] = a;
  }
  return MakePng(w, h, rgba);
}

// --- Synthetic DDS/TGA/BMP fixtures --------------------------------------------------
std::vector<uint8_t> MakeDdsHeader(uint32_t w, uint32_t h, uint32_t pf_flags,
                                   uint32_t fourcc_or_bitcount, uint32_t r, uint32_t g,
                                   uint32_t b, uint32_t a, uint32_t pitch) {
  std::vector<uint8_t> dds(128, 0);
  std::memcpy(dds.data(), "DDS ", 4);
  SetU32(dds, 4, 124);
  SetU32(dds, 8, 0x1 | 0x2 | 0x4 | 0x1000 | 0x80000);
  SetU32(dds, 12, h);
  SetU32(dds, 16, w);
  SetU32(dds, 20, pitch);
  SetU32(dds, 76, 32);
  SetU32(dds, 80, pf_flags);
  SetU32(dds, 84, fourcc_or_bitcount);
  SetU32(dds, 88, (pf_flags & 0x4u) ? 0u : fourcc_or_bitcount);
  SetU32(dds, 92, r);
  SetU32(dds, 96, g);
  SetU32(dds, 100, b);
  SetU32(dds, 104, a);
  SetU32(dds, 108, 0x1000);
  return dds;
}

std::vector<uint8_t> MakeDxt1Red() {
  auto dds = MakeDdsHeader(4, 4, 0x4, 0x31545844, 0, 0, 0, 0, 8);  // "DXT1"
  // c0 = red (0xF800), c1 = black, all indices 0 => solid red.
  dds.insert(dds.end(), {0x00, 0xF8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
  return dds;
}

std::vector<uint8_t> MakeDxt3WhiteAlpha136() {
  auto dds = MakeDdsHeader(4, 4, 0x4, 0x33545844, 0, 0, 0, 0, 16);  // "DXT3"
  // Explicit 4-bit alpha nibbles: 0x8 per pixel => 0x88 when expanded.
  for (int i = 0; i < 8; ++i) dds.push_back(0x88);
  // Color block: c0=c1=white, indices 0 => white.
  dds.insert(dds.end(), {0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00});
  return dds;
}

std::vector<uint8_t> MakeDxt5WhiteAlpha200() {
  auto dds = MakeDdsHeader(4, 4, 0x4, 0x35545844, 0, 0, 0, 0, 16);  // "DXT5"
  // BC3 alpha: a0=200, a1=0, all indices 0 => alpha 200.
  dds.insert(dds.end(), {200, 0, 0, 0, 0, 0, 0, 0});
  // Color block: c0=c1=white, indices 0 => white.
  dds.insert(dds.end(), {0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00});
  return dds;
}

std::vector<uint8_t> MakeDdsUncompressed(uint32_t w, uint32_t h,
                                          const std::vector<uint8_t>& bytes,
                                          uint32_t rmask, uint32_t gmask, uint32_t bmask,
                                          uint32_t amask) {
  auto dds = MakeDdsHeader(w, h, 0x41, 32, rmask, gmask, bmask, amask, w * 4);
  dds.insert(dds.end(), bytes.begin(), bytes.end());
  return dds;
}

std::vector<uint8_t> MakeTga2x2() {
  std::vector<uint8_t> tga(18, 0);
  tga[2] = 2;  // uncompressed true-color
  tga[12] = 2;
  tga[14] = 2;
  tga[16] = 32;
  tga[17] = 0x28;  // top-origin, 8 alpha bits
  // File stores B,G,R,A per pixel. Decoded RGBA should be R,G,B,A in top-left order.
  tga.insert(tga.end(), {
      0x03, 0x02, 0x01, 0xAA,  0x13, 0x12, 0x11, 0xBB,  // top row
      0x23, 0x22, 0x21, 0xCC,  0x33, 0x32, 0x31, 0xDD,  // bottom row
  });
  return tga;
}

std::vector<uint8_t> MakeBmp2x2() {
  std::vector<uint8_t> bmp(54, 0);
  bmp[0] = 'B';
  bmp[1] = 'M';
  SetU32(bmp, 2, 54 + 16);
  SetU32(bmp, 10, 54);
  SetU32(bmp, 14, 40);
  SetU32(bmp, 18, 2);
  SetU32(bmp, 22, 2);  // positive height => bottom-up
  bmp[26] = 1;         // planes
  bmp[28] = 24;        // bpp
  SetU32(bmp, 34, 16);
  // Row stride = ((2*3 + 3) / 4) * 4 = 8 bytes; bottom row first.
  bmp.insert(bmp.end(), {
      0x03, 0x02, 0x01,  0x13, 0x12, 0x11,  0, 0,  // bottom row: (1,2,3), (0x11,0x12,0x13)
      0x23, 0x22, 0x21,  0x33, 0x32, 0x31,  0, 0,  // top row
  });
  return bmp;
}

// --- Synthetic encrypted TPF builder -------------------------------------------------
constexpr uint8_t kTpfXor[4] = {0xA4, 0x3F, 0xA4, 0x3F};
constexpr uint8_t kTpfPassword[42] = {
    0x73, 0x2A, 0x63, 0x7D, 0x5F, 0x0A, 0xA6, 0xBD, 0x7D, 0x65, 0x7E, 0x67, 0x61, 0x2A,
    0x7F, 0x7F, 0x74, 0x61, 0x67, 0x5B, 0x60, 0x70, 0x45, 0x74, 0x5C, 0x22, 0x74, 0x5D,
    0x6E, 0x6A, 0x73, 0x41, 0x77, 0x6E, 0x46, 0x47, 0x77, 0x49, 0x0C, 0x4B, 0x46, 0x6F};

struct ZipCryptoKeys {
  uint32_t k0 = 0x12345678u, k1 = 0x23456789u, k2 = 0x34567890u;
  static uint32_t Crc(uint32_t crc, uint8_t b) {
    crc ^= b;
    for (int k = 0; k < 8; ++k) crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
    return crc;
  }
  void Update(uint8_t plain) {
    k0 = Crc(k0, plain);
    k1 = (k1 + (k0 & 0xFFu)) * 134775813u + 1u;
    k2 = Crc(k2, static_cast<uint8_t>(k1 >> 24));
  }
  uint8_t Encrypt(uint8_t plain) {
    const uint32_t temp = k2 | 2u;
    const uint8_t key = static_cast<uint8_t>(((temp * (temp ^ 1u)) >> 8) & 0xFFu);
    const uint8_t cipher = static_cast<uint8_t>(plain ^ key);
    Update(plain);
    return cipher;
  }
};

std::vector<uint8_t> MakeTpf(
    const std::vector<std::pair<std::string, std::vector<uint8_t>>>& entries,
    bool encrypt = true) {
  std::vector<uint8_t> out;
  struct Central {
    std::string name;
    uint32_t offset, crc, csize, usize, modtime, moddate;
  };
  std::vector<Central> central;
  const uint32_t modtime = 0xBB65;
  const uint32_t moddate = 0x5A5A;
  for (const auto& [name, data] : entries) {
    const uint32_t crc = StandardCrc(data.data(), data.size());
    std::vector<uint8_t> payload;
    if (!encrypt) {
      payload = data;
    } else {
      std::vector<uint8_t> comp;
      if (!data.empty()) {
        z_stream zs{};
        if (deflateInit2(&zs, 9, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK) {
          comp.resize(data.size() + data.size() / 8 + 64);
          zs.next_in = const_cast<Bytef*>(data.data());
          zs.avail_in = static_cast<uInt>(data.size());
          zs.next_out = comp.data();
          zs.avail_out = static_cast<uInt>(comp.size());
          const int rc = deflate(&zs, Z_FINISH);
          const size_t total = zs.total_out;
          deflateEnd(&zs);
          if (rc != Z_STREAM_END) comp.clear();
          else comp.resize(total);
        }
      }
      ZipCryptoKeys keys;
      for (uint8_t p : kTpfPassword) keys.Update(p);
      uint8_t hdr[12] = {};
      hdr[11] = static_cast<uint8_t>((modtime >> 8) & 0xFFu);
      for (uint8_t b : hdr) payload.push_back(keys.Encrypt(b));
      for (uint8_t b : comp) payload.push_back(keys.Encrypt(b));
    }
    const uint32_t offset = static_cast<uint32_t>(out.size());
    PutU32(out, 0x04034B50u);
    PutU16(out, encrypt ? 20 : 10);
    PutU16(out, encrypt ? 0x0009 : 0);  // bit 3: data descriptor; bit 0: encrypted
    PutU16(out, encrypt ? 8 : 0);       // DEFLATE or STORE
    PutU16(out, static_cast<uint16_t>(modtime));
    PutU16(out, static_cast<uint16_t>(moddate));
    PutU32(out, encrypt ? 0 : crc);
    PutU32(out, encrypt ? 0 : static_cast<uint32_t>(data.size()));
    PutU32(out, encrypt ? 0 : static_cast<uint32_t>(data.size()));
    PutU16(out, static_cast<uint16_t>(name.size()));
    PutU16(out, 0);
    out.insert(out.end(), name.begin(), name.end());
    out.insert(out.end(), payload.begin(), payload.end());
    if (encrypt) {
      PutU32(out, 0x08074B50u);
      PutU32(out, crc);
      PutU32(out, static_cast<uint32_t>(payload.size()));
      PutU32(out, static_cast<uint32_t>(data.size()));
    }
    central.push_back({name, offset, crc, static_cast<uint32_t>(payload.size()),
                       static_cast<uint32_t>(data.size()), modtime, moddate});
  }
  const uint32_t cd_offset = static_cast<uint32_t>(out.size());
  for (const auto& c : central) {
    PutU32(out, 0x02014B50u);
    PutU16(out, 20);
    PutU16(out, encrypt ? 20 : 10);
    PutU16(out, encrypt ? 0x0009 : 0);
    PutU16(out, encrypt ? 8 : 0);
    PutU16(out, static_cast<uint16_t>(c.modtime));
    PutU16(out, static_cast<uint16_t>(c.moddate));
    PutU32(out, c.crc);
    PutU32(out, c.csize);
    PutU32(out, c.usize);
    PutU16(out, static_cast<uint16_t>(c.name.size()));
    PutU16(out, 0);
    PutU16(out, 0);
    PutU16(out, 0);
    PutU16(out, 0);
    PutU32(out, 0);
    PutU32(out, c.offset);
    out.insert(out.end(), c.name.begin(), c.name.end());
  }
  const uint32_t cd_size = static_cast<uint32_t>(out.size()) - cd_offset;
  PutU32(out, 0x06054B50u);
  PutU16(out, 0);
  PutU16(out, 0);
  PutU16(out, static_cast<uint16_t>(central.size()));
  PutU16(out, static_cast<uint16_t>(central.size()));
  PutU32(out, cd_size);
  PutU32(out, cd_offset);
  PutU16(out, 0);
  for (size_t i = 0; i < out.size(); ++i) out[i] ^= kTpfXor[i & 3u];
  return out;
}

std::vector<uint8_t> BytesOf(const std::string& s) {
  return std::vector<uint8_t>(s.begin(), s.end());
}

void TestCrc() {
  const char* check = "123456789";
  Check(wos::mods::tpf::Crc32TexMod(reinterpret_cast<const uint8_t*>(check), 9) == 0x340BC6D9u,
        "TexMod CRC32 matches zlib CRC32 without final XOR");
  // Rows with padding must hash identically to tightly packed rows.
  std::vector<uint8_t> tight = {1, 2, 3, 4, 5, 6};
  std::vector<uint8_t> padded = {1, 2, 3, 0xEE, 0xEE, 4, 5, 6, 0xEE};
  const uint32_t a = wos::mods::tpf::Crc32TexMod(tight.data(), tight.size());
  const uint32_t b = wos::mods::tpf::Crc32TexModRows(padded.data(), 3, 2, 5);
  Check(a == b, "TexMod CRC rows ignore row padding");
}

void TestImageDecoders() {
  std::string err;

  // PNG channel order + alpha preserve.
  const std::vector<uint8_t> rgba = {10, 20, 30, 40, 50, 60, 70, 80,
                                     90, 100, 110, 120, 130, 140, 150, 160};
  const auto png = MakePng(2, 2, rgba);
  wos::mods::tpf::DecodedImage img;
  Check(wos::mods::tpf::DecodeImageBytes(png, "tex.png", img, &err), "PNG decodes");
  Check(img.width == 2 && img.height == 2 && img.rgba8 == rgba,
        "PNG preserves RGBA channel order and alpha");

  // DDS DXT1.
  Check(wos::mods::tpf::DecodeImageBytes(MakeDxt1Red(), "red.dds", img, &err),
        "DDS DXT1 decodes");
  Check(img.width == 4 && img.height == 4 && img.rgba8[0] == 255 && img.rgba8[1] == 0 &&
            img.rgba8[2] == 0 && img.rgba8[3] == 255,
        "DDS DXT1 red block decoded to RGBA8");

  // DDS DXT3 explicit alpha.
  Check(wos::mods::tpf::DecodeImageBytes(MakeDxt3WhiteAlpha136(), "white3.dds", img, &err),
        "DDS DXT3 decodes");
  Check(img.width == 4 && img.height == 4 && img.rgba8[0] == 255 && img.rgba8[1] == 255 &&
            img.rgba8[2] == 255 && img.rgba8[3] == 0x88,
        "DDS DXT3 explicit 4-bit alpha expanded to 8-bit");

  // DDS DXT5 alpha.
  Check(wos::mods::tpf::DecodeImageBytes(MakeDxt5WhiteAlpha200(), "white.dds", img, &err),
        "DDS DXT5 decodes");
  Check(img.width == 4 && img.height == 4 && img.rgba8[0] == 255 && img.rgba8[1] == 255 &&
            img.rgba8[2] == 255 && img.rgba8[3] == 200,
        "DDS DXT5 preserves interpolated/explicit alpha");

  // DDS uncompressed RGBA and BGRA order (no R/B swap).
  Check(wos::mods::tpf::DecodeImageBytes(
            MakeDdsUncompressed(1, 1, {0x11, 0x22, 0x33, 0x44}, 0x000000FFu, 0x0000FF00u,
                                0x00FF0000u, 0xFF000000u),
            "rgba.dds", img, &err),
        "DDS uncompressed RGBA decodes");
  Check(img.rgba8.size() == 4 && img.rgba8[0] == 0x11 && img.rgba8[1] == 0x22 &&
            img.rgba8[2] == 0x33 && img.rgba8[3] == 0x44,
        "DDS uncompressed RGBA channel order preserved");
  Check(wos::mods::tpf::DecodeImageBytes(
            MakeDdsUncompressed(1, 1, {0x33, 0x22, 0x11, 0x44}, 0x00FF0000u, 0x0000FF00u,
                                0x000000FFu, 0xFF000000u),
            "bgra.dds", img, &err),
        "DDS uncompressed BGRA decodes");
  Check(img.rgba8.size() == 4 && img.rgba8[0] == 0x11 && img.rgba8[1] == 0x22 &&
            img.rgba8[2] == 0x33 && img.rgba8[3] == 0x44,
        "DDS uncompressed BGRA converted to RGBA without swapping R/B");

  // TGA.
  Check(wos::mods::tpf::DecodeImageBytes(MakeTga2x2(), "tex.tga", img, &err),
        "TGA 32-bit decodes");
  Check(img.width == 2 && img.height == 2 && img.rgba8[0] == 0x01 && img.rgba8[1] == 0x02 &&
            img.rgba8[2] == 0x03 && img.rgba8[3] == 0xAA && img.rgba8[15] == 0xDD,
        "TGA top-origin BGRA -> RGBA channel order preserved");

  // BMP.
  Check(wos::mods::tpf::DecodeImageBytes(MakeBmp2x2(), "tex.bmp", img, &err),
        "BMP 24-bit decodes");
  Check(img.width == 2 && img.height == 2 && img.rgba8[0] == 0x21 && img.rgba8[1] == 0x22 &&
            img.rgba8[2] == 0x23 && img.rgba8[3] == 255 && img.rgba8[4] == 0x31 &&
            img.rgba8[5] == 0x32 && img.rgba8[6] == 0x33 && img.rgba8[8] == 0x01 &&
            img.rgba8[9] == 0x02 && img.rgba8[10] == 0x03,
        "BMP bottom-up BGR -> RGBA channel order preserved");

  // Corrupt image must fail cleanly and leave error set.
  std::vector<uint8_t> bad_png = png;
  bad_png[bad_png.size() / 2] ^= 0x7F;
  err.clear();
  wos::mods::tpf::DecodedImage untouched;
  Check(!wos::mods::tpf::DecodeImageBytes(bad_png, "bad.png", untouched, &err),
        "corrupt PNG is rejected");
  Check(!err.empty() && !untouched.Valid(), "corrupt PNG reports error without output");
  Check(!wos::mods::tpf::DecodeImageBytes({0x00, 0x01, 0x02}, "bad.dds", untouched, &err),
        "truncated DDS is rejected");
}

void TestSyntheticTpf() {
  const auto red = SolidPng(2, 2, 255, 0, 0, 255);
  const auto blue = SolidPng(2, 2, 0, 0, 255, 128);
  const std::vector<std::pair<std::string, std::vector<uint8_t>>> entries = {
      {"texmod.def", BytesOf("  0x11111111 | sub/red.png  \r\n"
                             "0x22222222|blue.png\r\n"
                             "0xDEADBEEF|missing.png\r\n\0")},
      {"sub/red.png", red},
      {"blue.png", blue},
      {"dup_0x11111111.png", red},  // duplicate hash, must not break parsing
      {"fallback_0x33333333.png", SolidPng(1, 1, 7, 8, 9, 10)},
      {"corrupt_0x44444444.png", BytesOf("not an image")},
  };
  const auto tpf = MakeTpf(entries);
  wos::mods::tpf::ParsedArchive parsed;
  std::string err;
  Check(wos::mods::tpf::ParseTpfBytes(tpf, "synthetic.tpf", true, parsed, &err),
        "synthetic encrypted TPF parses");
  Check(parsed.unique_texture_count == 4, "TPF counts declared unique hashes");
  Check(parsed.textures.size() == 3, "TPF exposes only successfully decoded textures");
  Check(!parsed.warnings.empty(), "corrupt TPF entry emits warning");

  bool saw_red = false, saw_blue = false, saw_fallback = false, saw_corrupt = false;
  for (const auto& t : parsed.textures) {
    if (t->hash == 0x11111111u) {
      saw_red = true;
      Check(t->image && t->image->width == 2 && t->image->height == 2 &&
                t->image->rgba8[0] == 255 && t->image->rgba8[2] == 0 &&
                t->image->rgba8[3] == 255,
            "TexMod def maps hash with whitespace/CRLF/relative path");
    }
    if (t->hash == 0x22222222u) {
      saw_blue = true;
      Check(t->image && t->image->rgba8[2] == 255 && t->image->rgba8[3] == 128,
            "TGA/PNG alpha preserved through TPF");
    }
    if (t->hash == 0x33333333u) {
      saw_fallback = true;
      Check(t->image && t->source_width == 1 && t->image->rgba8[0] == 7 &&
                t->image->rgba8[1] == 8 && t->image->rgba8[2] == 9 &&
                t->image->rgba8[3] == 10,
            "filename hash fallback works without texmod.def line");
    }
    if (t->hash == 0x44444444u) saw_corrupt = true;
  }
  Check(saw_red && saw_blue && saw_fallback, "all valid synthetic TPF textures present");
  Check(!saw_corrupt, "corrupt TPF entry is not exposed as an override");

  // Unencrypted STORE TPF also supported.
  const std::vector<std::pair<std::string, std::vector<uint8_t>>> plain_entries = {
      {"texmod.def", BytesOf("0x55555555|plain.png\n")}, {"plain.png", red}};
  Check(wos::mods::tpf::ParseTpfBytes(MakeTpf(plain_entries, false), "plain.tpf", true,
                                      parsed, &err),
        "unencrypted STORE TPF parses");
  Check(parsed.textures.size() == 1 && parsed.textures[0]->hash == 0x55555555u,
        "unencrypted TPF maps hash");

  // Corrupt archive fails cleanly.
  wos::mods::tpf::ParsedArchive bad;
  Check(!wos::mods::tpf::ParseTpfBytes({1, 2, 3, 4, 5}, "bad.tpf", true, bad, &err),
        "garbage TPF buffer is rejected");

  // Corrupt encrypted entry (CRC mismatch) is skipped by the parser.
  auto bad_tpf = MakeTpf({{"texmod.def", BytesOf("0x66666666|bad.png\n")},
                          {"bad.png", red}});
  // Flip a byte inside the encrypted payload of bad.png (near end of file before CD).
  bad_tpf[bad_tpf.size() - 120] ^= 0x5A;
  Check(wos::mods::tpf::ParseTpfBytes(bad_tpf, "badentry.tpf", true, parsed, &err),
        "TPF with corrupt entry still yields archive");
  Check(parsed.textures.empty() && !parsed.warnings.empty(),
        "corrupt encrypted TPF entry falls back (no override, warning logged)");
}

void TestRealFixture() {
  const std::filesystem::path fixture =
      std::filesystem::path(WOS_SOURCE_DIR) / "tests" / "data" / "tpf_example_blacksuit.tpf";
  wos::mods::tpf::ParsedArchive parsed;
  std::string err;
  Check(wos::mods::tpf::ParseTpfFile(fixture, "tpf_example_blacksuit.tpf", true, parsed, &err),
        "real-derived encrypted TPF fixture parses");
  Check(parsed.textures.size() == 2, "real-derived TPF exposes 2 textures");
  for (const auto& t : parsed.textures) {
    Check(t->Valid(), "real-derived TPF texture valid");
    bool nonzero = false;
    for (size_t i = 0; i < t->image->rgba8.size(); i += 4) {
      if (t->image->rgba8[i] || t->image->rgba8[i + 1] || t->image->rgba8[i + 2] ||
          t->image->rgba8[i + 3]) {
        nonzero = true;
        break;
      }
    }
    Check(nonzero, "real-derived TPF texture has non-zero RGBA pixels");
    if (t->hash == 0xC46B23D2u) {
      Check(t->image->width == 513 && t->image->height == 513,
            "C46B23D2 source image is 513x513");
      Check(t->image->rgba8[0] < 100 && t->image->rgba8[1] < 100 &&
                t->image->rgba8[2] < 100 && t->image->rgba8[3] > 200,
            "C46B23D2 corner pixel decodes as opaque dark RGBA");
    } else if (t->hash == 0x1C8A1F9Au) {
      Check(t->image->width == 256 && t->image->height == 128,
            "1C8A1F9A source image is 256x128");
    } else {
      Check(false, "unexpected hash in real-derived fixture");
    }
  }
}

void TestToggleAndOrder() {
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const std::filesystem::path root =
      std::filesystem::temp_directory_path() / ("wos_tpf_test_" + std::to_string(stamp));
  const std::filesystem::path mods_root = root / "mods";
  const std::filesystem::path game_root = root / "game";
  const std::filesystem::path cache_root = root / "cache";
  std::filesystem::create_directories(mods_root);
  std::filesystem::create_directories(game_root);

  const auto red = SolidPng(2, 2, 255, 0, 0, 255);
  const auto blue = SolidPng(2, 2, 0, 0, 255, 255);
  const uint32_t shared_hash = 0xCAFEBABEu;
  char defline[128];
  std::snprintf(defline, sizeof(defline), "0x%08X|tex.png\n", shared_hash);
  const auto red_tpf = MakeTpf({{"texmod.def", BytesOf(defline)}, {"tex.png", red}});
  const auto blue_tpf = MakeTpf({{"texmod.def", BytesOf(defline)}, {"tex.png", blue}});
  WriteFile(mods_root / "a_mod.TPF", red_tpf);
  WriteFile(mods_root / "b_mod.tpf", blue_tpf);
  WriteFile(mods_root / "c_corrupt.tpf", {9, 8, 7, 6, 5, 4, 3, 2, 1});

  wos::mods::Initialize(mods_root, game_root, cache_root);
  const auto mods = wos::mods::ListMods();
  auto find_mod = [&](const char* id) -> const wos::mods::ModEntry* {
    for (const auto& m : mods) {
      if (m.id == id) return &m;
    }
    return nullptr;
  };
  const auto* ma = find_mod("a_mod.TPF");
  const auto* mb = find_mod("b_mod.tpf");
  const auto* mc = find_mod("c_corrupt.tpf");
  Check(ma && ma->type == "TPF" && ma->is_archive && ma->enabled &&
            ma->texture_count == 1 && ma->matched_count == 1 && ma->skipped_count == 0,
        "uppercase .TPF listed with TPF type and counts");
  Check(mb && mb->type == "TPF" && mb->enabled && mb->texture_count == 1,
        "lowercase .tpf listed with TPF type");
  Check(mc && mc->type == "TPF" && mc->texture_count == 0,
        "corrupt .tpf is listed without aborting scan");

  Check(wos::mods::tpf::HasActiveOverrides(), "active TPF overrides flag set");
  auto cur = wos::mods::tpf::FindOverride(shared_hash);
  Check(cur && cur->mod_id == "b_mod.tpf" && cur->image->rgba8[2] == 255,
        "later .tpf in load order wins duplicate hash");
  const auto summary0 = wos::mods::tpf::GetSummary();
  Check(summary0.loaded_mods == 3 && summary0.active_overrides == 1,
        "summary reports loaded mods and active overrides");
  const uint32_t applied_before = summary0.applied;
  wos::mods::tpf::MarkApplied();
  Check(wos::mods::tpf::GetSummary().applied == applied_before + 1,
        "MarkApplied increments applied counter");

  const uint64_t gen0 = wos::mods::Generation();
  Check(wos::mods::SetModEnabled("b_mod.tpf", false), "disable later .tpf");
  Check(wos::mods::Generation() > gen0, "toggling .tpf bumps generation");
  cur = wos::mods::tpf::FindOverride(shared_hash);
  Check(cur && cur->mod_id == "a_mod.TPF" && cur->image->rgba8[0] == 255 &&
            cur->image->rgba8[2] == 0,
        "disabling later .tpf exposes earlier override live");

  Check(wos::mods::SetModEnabled("a_mod.TPF", false), "disable earlier .tpf");
  Check(!wos::mods::tpf::HasActiveOverrides(), "no active overrides after disabling all");
  Check(wos::mods::tpf::FindOverride(shared_hash) == nullptr,
        "override map has no stale entry after toggling OFF");
  Check(wos::mods::tpf::GetSummary().active_overrides == 0,
        "active override count drops to zero");

  // Persistence via shared mods_state.txt and Rescan.
  wos::mods::Rescan();
  const auto mods2 = wos::mods::ListMods();
  for (const auto& m : mods2) {
    if (m.id == "a_mod.TPF" || m.id == "b_mod.tpf")
      Check(!m.enabled, "disabled TPF state persists across rescan");
  }
  Check(wos::mods::SetModEnabled("a_mod.TPF", true), "re-enable earlier .tpf");
  cur = wos::mods::tpf::FindOverride(shared_hash);
  Check(cur && cur->mod_id == "a_mod.TPF" && cur->image->rgba8[0] == 255,
        "re-enabling .tpf restores override");

  wos::mods::tpf::Clear();
  Check(!wos::mods::tpf::HasActiveOverrides() && wos::mods::tpf::GetSummary().loaded_mods == 0,
        "Clear resets override state");

  std::error_code ec;
  std::filesystem::remove_all(root, ec);
}

}  // namespace

int main() {
  TestCrc();
  TestImageDecoders();
  TestSyntheticTpf();
  TestRealFixture();
  TestToggleAndOrder();
  if (g_failures) {
    std::fprintf(stderr, "%d tpf_loader test(s) failed\n", g_failures);
    return 1;
  }
  std::printf("wos_tpf_loader_test: all checks passed\n");
  return 0;
}
