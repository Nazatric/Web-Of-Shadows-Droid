#include "wos/tpf_loader.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <string_view>
#include <unordered_set>
#include <utility>

#include <zlib.h>

namespace wos::mods::tpf {

namespace {

inline uint16_t Le16(const uint8_t* p) noexcept {
  return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}
inline uint32_t Le32(const uint8_t* p) noexcept {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
inline uint32_t Be32(const uint8_t* p) noexcept {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

std::string Lower(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (unsigned char c : s) out.push_back(static_cast<char>(std::tolower(c)));
  return out;
}

std::string Trim(std::string_view s) {
  size_t a = 0;
  while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  size_t b = s.size();
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return std::string(s.substr(a, b - a));
}

std::string BaseName(std::string_view s) {
  const size_t pos = s.find_last_of("/\\");
  return pos == std::string_view::npos ? std::string(s) : std::string(s.substr(pos + 1));
}

std::string NormalizeZipPath(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) out.push_back(c == '\\' ? '/' : static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  while (out.size() >= 2 && out[0] == '.' && out[1] == '/') out.erase(0, 2);
  return out;
}

std::string ExtensionOf(const std::string& name) {
  const size_t slash = name.find_last_of("/\\");
  const size_t dot = name.find_last_of('.');
  if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return {};
  return Lower(name.substr(dot));
}

bool ReadWholeFile(const std::filesystem::path& path, std::vector<uint8_t>& out) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  std::fseek(f, 0, SEEK_END);
  const long sz = std::ftell(f);
  std::fseek(f, 0, SEEK_SET);
  if (sz <= 0 || sz > (512ll << 20)) {
    std::fclose(f);
    return false;
  }
  out.resize(static_cast<size_t>(sz));
  const size_t got = std::fread(out.data(), 1, out.size(), f);
  std::fclose(f);
  return got == out.size();
}

// ---------------------------------------------------------------------------
// TexMod CRC32 (reflected 0xEDB88320, init 0xFFFFFFFF, no final XOR)
// ---------------------------------------------------------------------------
const std::array<uint32_t, 256>& CrcTable() {
  static const std::array<uint32_t, 256> table = [] {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
      t[i] = c;
    }
    return t;
  }();
  return table;
}

// ---------------------------------------------------------------------------
// ZipCrypto (fixed 42-byte TexMod password) and ZIP reader
// ---------------------------------------------------------------------------
constexpr uint8_t kTexModPassword[42] = {
    0x73, 0x2A, 0x63, 0x7D, 0x5F, 0x0A, 0xA6, 0xBD, 0x7D, 0x65, 0x7E, 0x67, 0x61, 0x2A,
    0x7F, 0x7F, 0x74, 0x61, 0x67, 0x5B, 0x60, 0x70, 0x45, 0x74, 0x5C, 0x22, 0x74, 0x5D,
    0x6E, 0x6A, 0x73, 0x41, 0x77, 0x6E, 0x46, 0x47, 0x77, 0x49, 0x0C, 0x4B, 0x46, 0x6F};

struct ZipCryptoKeys {
  uint32_t k0 = 0x12345678u;
  uint32_t k1 = 0x23456789u;
  uint32_t k2 = 0x34567890u;

  void Update(uint8_t plain) {
    const auto& tab = CrcTable();
    k0 = (k0 >> 8) ^ tab[(k0 ^ plain) & 0xFFu];
    k1 = (k1 + (k0 & 0xFFu)) * 134775813u + 1u;
    k2 = (k2 >> 8) ^ tab[(k2 ^ (k1 >> 24)) & 0xFFu];
  }

  uint8_t Decrypt(uint8_t cipher) {
    const uint32_t temp = k2 | 2u;
    const uint8_t key = static_cast<uint8_t>(((temp * (temp ^ 1u)) >> 8) & 0xFFu);
    const uint8_t plain = static_cast<uint8_t>(cipher ^ key);
    Update(plain);
    return plain;
  }
};

struct ZipEntry {
  std::string name;
  uint16_t flags = 0;
  uint16_t method = 0;
  uint16_t mod_time = 0;
  uint32_t crc = 0;
  uint32_t comp_size = 0;
  uint32_t uncomp_size = 0;
  uint32_t local_offset = 0;
};

bool ReadZipDirectory(const std::vector<uint8_t>& zip, std::vector<ZipEntry>& entries,
                      std::string* error) {
  auto fail = [&](const char* msg) {
    if (error) *error = msg;
    return false;
  };
  if (zip.size() < 22) return fail("archive is too short to be a ZIP/TexMod file");
  size_t eocd = std::numeric_limits<size_t>::max();
  const size_t min_pos = zip.size() > 65557 ? zip.size() - 65557 : 0;
  for (size_t i = zip.size() - 22;; --i) {
    if (Le32(zip.data() + i) == 0x06054B50u) {
      const uint16_t comment_len = Le16(zip.data() + i + 20);
      if (i + 22 + comment_len == zip.size()) {
        eocd = i;
        break;
      }
      if (eocd == std::numeric_limits<size_t>::max()) eocd = i;
    }
    if (i == min_pos) break;
  }
  if (eocd == std::numeric_limits<size_t>::max()) return fail("ZIP end-of-central-directory not found");
  const uint16_t disk = Le16(zip.data() + eocd + 4);
  const uint16_t cd_disk = Le16(zip.data() + eocd + 6);
  const uint16_t entries_disk = Le16(zip.data() + eocd + 8);
  const uint16_t entries_total = Le16(zip.data() + eocd + 10);
  const uint32_t cd_size = Le32(zip.data() + eocd + 12);
  const uint32_t cd_offset = Le32(zip.data() + eocd + 16);
  if (disk != 0 || cd_disk != 0 || entries_disk != entries_total) return fail("multi-disk ZIP archives are not supported");
  if (entries_total == 0xFFFFu || cd_offset == 0xFFFFFFFFu || cd_size == 0xFFFFFFFFu)
    return fail("ZIP64 TexMod archives are not supported");
  if (static_cast<uint64_t>(cd_offset) + cd_size > zip.size())
    return fail("ZIP central directory lies outside the archive");
  size_t pos = cd_offset;
  const size_t cd_end = static_cast<size_t>(cd_offset) + cd_size;
  entries.clear();
  entries.reserve(entries_total);
  for (uint32_t i = 0; i < entries_total; ++i) {
    if (pos + 46 > cd_end || Le32(zip.data() + pos) != 0x02014B50u)
      return fail("malformed ZIP central directory entry");
    ZipEntry e;
    e.flags = Le16(zip.data() + pos + 8);
    e.method = Le16(zip.data() + pos + 10);
    e.mod_time = Le16(zip.data() + pos + 12);
    e.crc = Le32(zip.data() + pos + 16);
    e.comp_size = Le32(zip.data() + pos + 20);
    e.uncomp_size = Le32(zip.data() + pos + 24);
    const uint16_t name_len = Le16(zip.data() + pos + 28);
    const uint16_t extra_len = Le16(zip.data() + pos + 30);
    const uint16_t comment_len = Le16(zip.data() + pos + 32);
    e.local_offset = Le32(zip.data() + pos + 42);
    const size_t name_pos = pos + 46;
    if (name_pos + name_len + extra_len + comment_len > cd_end)
      return fail("malformed ZIP central directory name/extra");
    e.name.assign(reinterpret_cast<const char*>(zip.data() + name_pos), name_len);
    if (e.comp_size > (256u << 20) || e.uncomp_size > (256u << 20))
      return fail("ZIP entry is implausibly large");
    entries.push_back(std::move(e));
    pos = name_pos + name_len + extra_len + comment_len;
  }
  return true;
}

bool ExtractZipEntry(const std::vector<uint8_t>& zip, const ZipEntry& e,
                     std::vector<uint8_t>& out, std::string* error) {
  auto fail = [&](const char* msg) {
    if (error) *error = msg;
    return false;
  };
  out.clear();
  if (static_cast<uint64_t>(e.local_offset) + 30 > zip.size())
    return fail("ZIP local header lies outside the archive");
  const uint8_t* lh = zip.data() + e.local_offset;
  if (Le32(lh) != 0x04034B50u) return fail("malformed ZIP local header");
  const uint16_t local_flags = Le16(lh + 6);
  const uint16_t local_method = Le16(lh + 8);
  const uint16_t local_modtime = Le16(lh + 10);
  const uint16_t name_len = Le16(lh + 26);
  const uint16_t extra_len = Le16(lh + 28);
  const uint64_t data_off = static_cast<uint64_t>(e.local_offset) + 30 + name_len + extra_len;
  if (data_off + e.comp_size > zip.size()) return fail("ZIP entry data lies outside the archive");
  const uint16_t flags = e.flags ? e.flags : local_flags;
  const uint16_t method = e.method ? e.method : local_method;
  const uint8_t* raw = zip.data() + data_off;
  std::vector<uint8_t> payload;
  if (flags & 1u) {
    if (e.comp_size < 12) return fail("ZIP encrypted entry is shorter than its header");
    ZipCryptoKeys keys;
    for (uint8_t p : kTexModPassword) keys.Update(p);
    uint8_t header[12];
    for (size_t i = 0; i < sizeof(header); ++i) header[i] = keys.Decrypt(raw[i]);
    const uint8_t expect_modtime = static_cast<uint8_t>((local_modtime >> 8) & 0xFFu);
    const uint8_t expect_crc = static_cast<uint8_t>((e.crc >> 24) & 0xFFu);
    const uint8_t check = header[11];
    const bool ok = (flags & 8u) ? (check == expect_modtime || check == expect_crc)
                                 : (check == expect_crc || check == expect_modtime);
    if (!ok) return fail("ZipCrypto password/check byte mismatch (not a TexMod TPF?)");
    payload.resize(e.comp_size - 12);
    for (size_t i = 0; i < payload.size(); ++i)
      payload[i] = keys.Decrypt(raw[12 + i]);
  } else {
    payload.assign(raw, raw + e.comp_size);
  }
  if (method == 0) {  // STORE
    if (payload.size() != e.uncomp_size) return fail("stored ZIP entry size mismatch");
    out = std::move(payload);
  } else if (method == 8) {  // DEFLATE
    if (e.uncomp_size == 0) return fail("empty deflated ZIP entry");
    out.assign(e.uncomp_size, 0);
    z_stream zs{};
    if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) return fail("zlib inflateInit2 failed");
    zs.next_in = payload.data();
    zs.avail_in = static_cast<uInt>(payload.size());
    zs.next_out = out.data();
    zs.avail_out = static_cast<uInt>(out.size());
    const int ret = inflate(&zs, Z_FINISH);
    const uLong total = zs.total_out;
    inflateEnd(&zs);
    if (ret != Z_STREAM_END || total != e.uncomp_size)
      return fail("deflated ZIP entry is corrupt or truncated");
  } else {
    return fail("unsupported ZIP compression method");
  }
  if (e.crc != 0) {
    uLong c = crc32(0L, Z_NULL, 0);
    c = crc32(c, out.data(), static_cast<uInt>(out.size()));
    if (static_cast<uint32_t>(c) != e.crc) return fail("ZIP entry CRC32 mismatch");
  }
  return true;
}

// ---------------------------------------------------------------------------
// texmod.def and filename hash fallback
// ---------------------------------------------------------------------------
struct DefMap {
  std::unordered_map<std::string, std::vector<uint32_t>> by_full;
  std::unordered_map<std::string, std::vector<uint32_t>> by_base;
};

void AddUnique(std::vector<uint32_t>& v, uint32_t h) {
  if (std::find(v.begin(), v.end(), h) == v.end()) v.push_back(h);
}

bool ParseDefHash(std::string_view s, uint32_t& out) {
  std::string t = Trim(s);
  if (t.size() >= 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) t.erase(0, 2);
  if (t.empty() || t.size() > 8) return false;
  uint32_t v = 0;
  for (char c : t) {
    const int d = std::isxdigit(static_cast<unsigned char>(c))
                      ? (std::isdigit(static_cast<unsigned char>(c))
                             ? c - '0'
                             : 10 + std::tolower(static_cast<unsigned char>(c)) - 'a')
                      : -1;
    if (d < 0) return false;
    v = (v << 4) | static_cast<uint32_t>(d);
  }
  out = v;
  return true;
}

DefMap ParseTexmodDef(const std::vector<uint8_t>& bytes) {
  DefMap def;
  std::string content(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  // texmod.def ends with a NUL byte; treat NUL as a line separator as well.
  for (char& c : content) {
    if (c == '\0' || c == '\r') c = '\n';
  }
  size_t start = 0;
  while (start <= content.size()) {
    size_t end = content.find('\n', start);
    if (end == std::string::npos) end = content.size();
    const std::string line = Trim(std::string_view(content).substr(start, end - start));
    start = end + 1;
    if (line.empty()) continue;
    const size_t bar = line.find('|');
    if (bar == std::string::npos) continue;
    uint32_t hash = 0;
    if (!ParseDefHash(std::string_view(line).substr(0, bar), hash)) continue;
    std::string filename = Trim(std::string_view(line).substr(bar + 1));
    if (filename.size() >= 2 && ((filename.front() == '"' && filename.back() == '"') ||
                                 (filename.front() == '\'' && filename.back() == '\'')))
      filename = filename.substr(1, filename.size() - 2);
    if (filename.empty()) continue;
    const std::string full = NormalizeZipPath(filename);
    const std::string base = BaseName(full);
    AddUnique(def.by_full[full], hash);
    AddUnique(def.by_base[base], hash);
  }
  return def;
}

uint32_t HashFromFilename(const std::string& name, bool& found) {
  found = false;
  uint32_t hash = 0;
  const size_t n = name.size();
  for (size_t i = 0; i + 10 <= n; ++i) {
    if (name[i] != '0' || (name[i + 1] != 'x' && name[i + 1] != 'X')) continue;
    uint32_t v = 0;
    bool ok = true;
    for (size_t k = 0; k < 8; ++k) {
      const char c = name[i + 2 + k];
      if (!std::isxdigit(static_cast<unsigned char>(c))) {
        ok = false;
        break;
      }
      const uint32_t d = std::isdigit(static_cast<unsigned char>(c))
                             ? static_cast<uint32_t>(c - '0')
                             : static_cast<uint32_t>(10 + std::tolower(static_cast<unsigned char>(c)) - 'a');
      v = (v << 4) | d;
    }
    if (!ok) continue;
    if (i + 10 < n && std::isxdigit(static_cast<unsigned char>(name[i + 10]))) continue;
    hash = v;
    found = true;
  }
  return hash;
}

// ---------------------------------------------------------------------------
// PNG decoder (zlib-based; 8/16-bit gray/RGB/RGBA/palette, non-interlaced)
// ---------------------------------------------------------------------------
uint8_t Paeth(uint8_t a, uint8_t b, uint8_t c) noexcept {
  const int p = static_cast<int>(a) + static_cast<int>(b) - static_cast<int>(c);
  const int pa = std::abs(p - static_cast<int>(a));
  const int pb = std::abs(p - static_cast<int>(b));
  const int pc = std::abs(p - static_cast<int>(c));
  if (pa <= pb && pa <= pc) return a;
  return pb <= pc ? b : c;
}

bool DecodePng(const uint8_t* data, size_t size, DecodedImage& out, std::string* error) {
  auto fail = [&](const char* msg) {
    if (error) *error = msg;
    return false;
  };
  static const uint8_t kSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  if (size < 33 || std::memcmp(data, kSig, 8) != 0) return fail("invalid PNG signature");
  uint32_t width = 0, height = 0;
  uint8_t bit_depth = 0, color_type = 0;
  bool have_ihdr = false, have_iend = false;
  std::vector<uint8_t> idat;
  std::vector<uint8_t> plte;
  std::vector<uint8_t> trns;
  size_t pos = 8;
  while (pos + 12 <= size) {
    const uint32_t len = Be32(data + pos);
    if (len > size - pos - 12) return fail("PNG chunk is truncated");
    const uint8_t* type = data + pos + 4;
    const uint8_t* payload = data + pos + 8;
    const uint32_t stored_crc = Be32(payload + len);
    uLong crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, type, 4);
    if (len) crc = crc32(crc, payload, len);
    if (static_cast<uint32_t>(crc) != stored_crc) return fail("PNG chunk CRC mismatch");
    if (std::memcmp(type, "IHDR", 4) == 0) {
      if (len != 13) return fail("bad PNG IHDR length");
      width = Be32(payload);
      height = Be32(payload + 4);
      bit_depth = payload[8];
      color_type = payload[9];
      if (payload[10] != 0 || payload[11] != 0) return fail("unsupported PNG compression/filter method");
      if (payload[12] != 0) return fail("interlaced PNG textures are not supported");
      if (width == 0 || height == 0 || width > 8192 || height > 8192)
        return fail("PNG dimensions out of range");
      if ((bit_depth != 8 && bit_depth != 16) ||
          (color_type != 0 && color_type != 2 && color_type != 3 && color_type != 4 &&
           color_type != 6))
        return fail("unsupported PNG bit depth / color type");
      if (color_type == 3 && bit_depth != 8) return fail("unsupported PNG palette bit depth");
      have_ihdr = true;
    } else if (std::memcmp(type, "PLTE", 4) == 0) {
      if (len == 0 || (len % 3) != 0 || len > 768) return fail("bad PNG palette");
      plte.assign(payload, payload + len);
    } else if (std::memcmp(type, "tRNS", 4) == 0) {
      trns.assign(payload, payload + len);
    } else if (std::memcmp(type, "IDAT", 4) == 0) {
      if (idat.size() + len > (512u << 20)) return fail("PNG image data is too large");
      idat.insert(idat.end(), payload, payload + len);
    } else if (std::memcmp(type, "IEND", 4) == 0) {
      have_iend = true;
      break;
    }
    pos += 12 + len;
  }
  if (!have_ihdr || !have_iend || idat.empty()) return fail("incomplete PNG file");
  uint32_t channels = 1;
  switch (color_type) {
    case 0: channels = 1; break;
    case 2: channels = 3; break;
    case 3: channels = 1; break;
    case 4: channels = 2; break;
    case 6: channels = 4; break;
  }
  const uint32_t bytes_per_sample = bit_depth / 8u;
  const size_t row_bytes = static_cast<size_t>(width) * channels * bytes_per_sample;
  if (row_bytes == 0 || row_bytes > (64u << 20)) return fail("PNG row is too large");
  if (static_cast<uint64_t>(row_bytes + 1) * height > (512u << 20))
    return fail("PNG uncompressed size is too large");
  const size_t expected = (row_bytes + 1) * height;
  std::vector<uint8_t> raw(expected);
  uLongf dest_len = static_cast<uLongf>(expected);
  const int zr = uncompress(raw.data(), &dest_len, idat.data(), static_cast<uLong>(idat.size()));
  if (zr != Z_OK || dest_len != expected) return fail("PNG zlib stream is corrupt");
  std::vector<uint8_t> prev(row_bytes, 0), cur(row_bytes, 0);
  const size_t bpp = channels * bytes_per_sample;
  out.width = width;
  out.height = height;
  out.rgba8.assign(static_cast<size_t>(width) * height * 4u, 0);
  out.format = "PNG";
  size_t raw_pos = 0;
  for (uint32_t y = 0; y < height; ++y) {
    const uint8_t filter = raw[raw_pos++];
    if (filter > 4) return fail("PNG row uses an invalid filter");
    std::memcpy(cur.data(), raw.data() + raw_pos, row_bytes);
    raw_pos += row_bytes;
    for (size_t i = 0; i < row_bytes; ++i) {
      const uint8_t a = i >= bpp ? cur[i - bpp] : 0;
      const uint8_t b = prev[i];
      const uint8_t c = i >= bpp ? prev[i - bpp] : 0;
      switch (filter) {
        case 0: break;
        case 1: cur[i] = static_cast<uint8_t>(cur[i] + a); break;
        case 2: cur[i] = static_cast<uint8_t>(cur[i] + b); break;
        case 3: cur[i] = static_cast<uint8_t>(cur[i] + ((static_cast<int>(a) + b) >> 1)); break;
        case 4: cur[i] = static_cast<uint8_t>(cur[i] + Paeth(a, b, c)); break;
      }
    }
    uint8_t* dst = out.rgba8.data() + static_cast<size_t>(y) * width * 4u;
    const uint8_t* row = cur.data();
    const uint32_t step = bytes_per_sample;
    if (color_type == 0) {
      for (uint32_t x = 0; x < width; ++x) {
        const uint8_t v = row[x * step];
        dst[x * 4 + 0] = v;
        dst[x * 4 + 1] = v;
        dst[x * 4 + 2] = v;
        dst[x * 4 + 3] = 255;
      }
    } else if (color_type == 2) {
      for (uint32_t x = 0; x < width; ++x) {
        const size_t off = x * 3 * step;
        dst[x * 4 + 0] = row[off + 0];
        dst[x * 4 + 1] = row[off + step];
        dst[x * 4 + 2] = row[off + 2 * step];
        dst[x * 4 + 3] = 255;
      }
    } else if (color_type == 3) {
      const size_t palette_entries = plte.size() / 3;
      for (uint32_t x = 0; x < width; ++x) {
        const uint8_t idx = row[x];
        if (idx >= palette_entries) return fail("PNG palette index out of range");
        dst[x * 4 + 0] = plte[idx * 3 + 0];
        dst[x * 4 + 1] = plte[idx * 3 + 1];
        dst[x * 4 + 2] = plte[idx * 3 + 2];
        dst[x * 4 + 3] = idx < trns.size() ? trns[idx] : 255;
      }
    } else if (color_type == 4) {
      for (uint32_t x = 0; x < width; ++x) {
        const size_t off = x * 2 * step;
        const uint8_t v = row[off];
        const uint8_t a = row[off + step];
        dst[x * 4 + 0] = v;
        dst[x * 4 + 1] = v;
        dst[x * 4 + 2] = v;
        dst[x * 4 + 3] = a;
      }
    } else {
      for (uint32_t x = 0; x < width; ++x) {
        const size_t off = x * 4 * step;
        dst[x * 4 + 0] = row[off + 0];
        dst[x * 4 + 1] = row[off + step];
        dst[x * 4 + 2] = row[off + 2 * step];
        dst[x * 4 + 3] = row[off + 3 * step];
      }
    }
    prev.swap(cur);
  }
  return true;
}

// ---------------------------------------------------------------------------
// DDS / BC1-3 decoder
// ---------------------------------------------------------------------------
void Expand565(uint16_t c, uint8_t rgb[3]) noexcept {
  const uint8_t r = static_cast<uint8_t>((c >> 11) & 0x1F);
  const uint8_t g = static_cast<uint8_t>((c >> 5) & 0x3F);
  const uint8_t b = static_cast<uint8_t>(c & 0x1F);
  rgb[0] = static_cast<uint8_t>((r << 3) | (r >> 2));
  rgb[1] = static_cast<uint8_t>((g << 2) | (g >> 4));
  rgb[2] = static_cast<uint8_t>((b << 3) | (b >> 2));
}

void DecodeBc1ColorBlock(const uint8_t* blk, bool force_four_color, uint8_t out[16][4]) {
  const uint16_t c0 = Le16(blk);
  const uint16_t c1 = Le16(blk + 2);
  const uint32_t bits = Le32(blk + 4);
  uint8_t pal[4][4]{};
  Expand565(c0, pal[0]);
  Expand565(c1, pal[1]);
  pal[0][3] = 255;
  pal[1][3] = 255;
  const bool four = force_four_color || c0 > c1;
  if (four) {
    for (int k = 0; k < 3; ++k) {
      pal[2][k] = static_cast<uint8_t>((2 * pal[0][k] + pal[1][k] + 1) / 3);
      pal[3][k] = static_cast<uint8_t>((pal[0][k] + 2 * pal[1][k] + 1) / 3);
    }
    pal[2][3] = 255;
    pal[3][3] = 255;
  } else {
    for (int k = 0; k < 3; ++k)
      pal[2][k] = static_cast<uint8_t>((pal[0][k] + pal[1][k] + 1) >> 1);
    pal[2][3] = 255;
    pal[3][0] = pal[3][1] = pal[3][2] = pal[3][3] = 0;
  }
  for (int i = 0; i < 16; ++i) {
    const uint32_t code = (bits >> (2 * i)) & 3u;
    std::memcpy(out[i], pal[code], 4);
  }
}

void DecodeBc3AlphaBlock(const uint8_t* blk, uint8_t out_alpha[16]) {
  const uint8_t a0 = blk[0], a1 = blk[1];
  uint8_t palette[8]{a0, a1};
  if (a0 > a1) {
    for (int k = 2; k < 8; ++k)
      palette[k] = static_cast<uint8_t>(((8 - k) * a0 + (k - 1) * a1 + 3) / 7);
  } else {
    for (int k = 2; k < 6; ++k)
      palette[k] = static_cast<uint8_t>(((6 - k) * a0 + (k - 1) * a1 + 2) / 5);
    palette[6] = 0;
    palette[7] = 255;
  }
  uint64_t bits = 0;
  for (int i = 0; i < 6; ++i) bits |= static_cast<uint64_t>(blk[2 + i]) << (8 * i);
  for (int i = 0; i < 16; ++i) out_alpha[i] = palette[(bits >> (3 * i)) & 7u];
}

uint8_t MaskShift(uint32_t mask, uint32_t& max_value) noexcept {
  uint8_t shift = 0;
  while (mask && !(mask & 1u)) {
    mask >>= 1;
    ++shift;
  }
  max_value = mask;
  return shift;
}

uint8_t ExtractChannel(uint32_t pixel, uint32_t mask, uint8_t shift, uint32_t max_value) noexcept {
  if (!mask || !max_value) return 0;
  const uint32_t v = (pixel & mask) >> shift;
  return static_cast<uint8_t>((v * 255u + max_value / 2u) / max_value);
}

struct PixelMasks {
  uint32_t r = 0x00FF0000u, g = 0x0000FF00u, b = 0x000000FFu, a = 0xFF000000u;
  uint8_t rs = 0, gs = 0, bs = 0, as = 0;
  uint32_t rm = 0, gm = 0, bm = 0, am = 0;

  void Prepare() {
    rs = MaskShift(r, rm);
    gs = MaskShift(g, gm);
    bs = MaskShift(b, bm);
    as = MaskShift(a, am);
  }
  void Store(uint32_t pixel, uint8_t* dst) const noexcept {
    dst[0] = ExtractChannel(pixel, r, rs, rm);
    dst[1] = ExtractChannel(pixel, g, gs, gm);
    dst[2] = ExtractChannel(pixel, b, bs, bm);
    dst[3] = a ? ExtractChannel(pixel, a, as, am) : 255;
  }
};

bool DecodeDds(const uint8_t* data, size_t size, DecodedImage& out, std::string* error) {
  auto fail = [&](const char* msg) {
    if (error) *error = msg;
    return false;
  };
  if (size < 128 || std::memcmp(data, "DDS ", 4) != 0) return fail("invalid DDS header");
  if (Le32(data + 4) != 124) return fail("bad DDS header size");
  const uint32_t height = Le32(data + 12);
  const uint32_t width = Le32(data + 16);
  const uint32_t pitch = Le32(data + 20);
  if (width == 0 || height == 0 || width > 8192 || height > 8192)
    return fail("DDS dimensions out of range");
  const uint32_t pf_flags = Le32(data + 80);
  const uint32_t fourcc = Le32(data + 84);
  const uint32_t bitcount = Le32(data + 88);
  const uint8_t* payload = data + 128;
  const size_t payload_size = size - 128;
  out.width = width;
  out.height = height;
  out.rgba8.assign(static_cast<size_t>(width) * height * 4u, 0);
  out.format = "DDS";
  if (pf_flags & 0x4u) {  // DDPF_FOURCC
    char cc[4];
    std::memcpy(cc, &fourcc, 4);
    const bool dxt1 = std::memcmp(cc, "DXT1", 4) == 0;
    const bool dxt3 = std::memcmp(cc, "DXT2", 4) == 0 || std::memcmp(cc, "DXT3", 4) == 0;
    const bool dxt5 = std::memcmp(cc, "DXT4", 4) == 0 || std::memcmp(cc, "DXT5", 4) == 0;
    if (!dxt1 && !dxt3 && !dxt5) return fail("unsupported DDS FourCC (need DXT1/3/5)");
    const uint32_t bpb = dxt1 ? 8u : 16u;
    const uint32_t bx_count = (width + 3) / 4;
    const uint32_t by_count = (height + 3) / 4;
    const uint64_t needed = static_cast<uint64_t>(bx_count) * by_count * bpb;
    if (needed > payload_size) return fail("truncated DDS DXT payload");
    uint8_t block[16][4];
    for (uint32_t by = 0; by < by_count; ++by) {
      for (uint32_t bx = 0; bx < bx_count; ++bx) {
        const uint8_t* src = payload + (static_cast<size_t>(by) * bx_count + bx) * bpb;
        if (dxt1) {
          DecodeBc1ColorBlock(src, false, block);
        } else if (dxt3) {
          DecodeBc1ColorBlock(src + 8, true, block);
          for (int i = 0; i < 16; ++i) {
            const uint8_t nib = (i & 1) ? (src[i / 2] >> 4) : (src[i / 2] & 0x0F);
            block[i][3] = static_cast<uint8_t>(nib * 17);
          }
        } else {
          DecodeBc1ColorBlock(src + 8, true, block);
          uint8_t alpha[16];
          DecodeBc3AlphaBlock(src, alpha);
          for (int i = 0; i < 16; ++i) block[i][3] = alpha[i];
        }
        for (uint32_t py = 0; py < 4; ++py) {
          const uint32_t y = by * 4 + py;
          if (y >= height) break;
          for (uint32_t px = 0; px < 4; ++px) {
            const uint32_t x = bx * 4 + px;
            if (x >= width) break;
            std::memcpy(out.rgba8.data() + (static_cast<size_t>(y) * width + x) * 4u,
                        block[py * 4 + px], 4);
          }
        }
      }
    }
    return true;
  }
  if (pf_flags & 0x40u) {  // DDPF_RGB
    if (bitcount != 32 && bitcount != 24) return fail("unsupported DDS uncompressed bit count");
    PixelMasks masks;
    masks.r = Le32(data + 92);
    masks.g = Le32(data + 96);
    masks.b = Le32(data + 100);
    masks.a = Le32(data + 104);
    if (!masks.r && !masks.g && !masks.b) {
      masks = PixelMasks{};
      if (bitcount == 24) masks.a = 0;
    }
    if (bitcount == 24) masks.a = 0;
    masks.Prepare();
    const uint32_t bytes_per_pixel = bitcount / 8u;
    const size_t tight_pitch = static_cast<size_t>(width) * bytes_per_pixel;
    const size_t row_pitch = pitch >= tight_pitch ? pitch : tight_pitch;
    if (static_cast<uint64_t>(row_pitch) * height > payload_size)
      return fail("truncated DDS uncompressed payload");
    for (uint32_t y = 0; y < height; ++y) {
      const uint8_t* row = payload + static_cast<size_t>(y) * row_pitch;
      uint8_t* dst = out.rgba8.data() + static_cast<size_t>(y) * width * 4u;
      for (uint32_t x = 0; x < width; ++x) {
        uint32_t pixel = 0;
        if (bytes_per_pixel == 4) pixel = Le32(row + x * 4);
        else pixel = static_cast<uint32_t>(row[x * 3]) |
                     (static_cast<uint32_t>(row[x * 3 + 1]) << 8) |
                     (static_cast<uint32_t>(row[x * 3 + 2]) << 16);
        masks.Store(pixel, dst + x * 4);
      }
    }
    return true;
  }
  return fail("unsupported DDS pixel format");
}

// ---------------------------------------------------------------------------
// TGA decoder
// ---------------------------------------------------------------------------
bool DecodeTga(const uint8_t* data, size_t size, DecodedImage& out, std::string* error) {
  auto fail = [&](const char* msg) {
    if (error) *error = msg;
    return false;
  };
  if (size < 18) return fail("TGA header is truncated");
  const uint8_t id_len = data[0];
  const uint8_t cmap_type = data[1];
  const uint8_t image_type = data[2];
  const uint16_t cmap_len = Le16(data + 5);
  const uint8_t cmap_depth = data[7];
  const uint16_t width = Le16(data + 12);
  const uint16_t height = Le16(data + 14);
  const uint8_t bpp = data[16];
  const uint8_t desc = data[17];
  if (width == 0 || height == 0 || width > 8192 || height > 8192)
    return fail("TGA dimensions out of range");
  const bool rle = image_type == 9 || image_type == 10 || image_type == 11;
  const bool truecolor = (image_type == 2 || image_type == 10);
  const bool grayscale = (image_type == 3 || image_type == 11);
  const bool colormapped = (image_type == 1 || image_type == 9);
  if (!truecolor && !grayscale && !colormapped) return fail("unsupported TGA image type");
  const size_t cmap_entry_bytes = (cmap_depth + 7) / 8;
  const size_t cmap_bytes = cmap_type ? static_cast<size_t>(cmap_len) * cmap_entry_bytes : 0;
  const size_t pixel_bytes = (bpp + 7) / 8;
  if (pixel_bytes == 0 || (truecolor && pixel_bytes != 3 && pixel_bytes != 4) ||
      (grayscale && pixel_bytes != 1 && pixel_bytes != 2) ||
      (colormapped && pixel_bytes != 1))
    return fail("unsupported TGA pixel depth");
  size_t pos = 18 + id_len + cmap_bytes;
  if (pos > size) return fail("TGA header/data offsets are truncated");
  if (colormapped && !cmap_type) return fail("colormapped TGA is missing its color map");
  const uint8_t* cmap = cmap_type ? data + 18 + id_len : nullptr;
  if (cmap_type && (cmap_entry_bytes != 3 && cmap_entry_bytes != 4))
    return fail("unsupported TGA color map depth");
  const size_t pixel_count = static_cast<size_t>(width) * height;
  if (pixel_count > (64u << 20)) return fail("TGA pixel count is too large");
  std::vector<uint8_t> raw(pixel_count * pixel_bytes);
  if (!rle) {
    if (pos + raw.size() > size) return fail("truncated TGA pixel data");
    std::memcpy(raw.data(), data + pos, raw.size());
  } else {
    size_t wpos = 0;
    while (wpos < raw.size()) {
      if (pos >= size) return fail("truncated TGA RLE packet");
      const uint8_t header = data[pos++];
      const size_t count = static_cast<size_t>(header & 0x7F) + 1;
      if (wpos + count * pixel_bytes > raw.size()) return fail("TGA RLE packet overruns image");
      if (header & 0x80) {
        if (pos + pixel_bytes > size) return fail("truncated TGA RLE pixel");
        for (size_t i = 0; i < count; ++i)
          std::memcpy(raw.data() + wpos + i * pixel_bytes, data + pos, pixel_bytes);
        pos += pixel_bytes;
      } else {
        const size_t bytes = count * pixel_bytes;
        if (pos + bytes > size) return fail("truncated TGA raw packet");
        std::memcpy(raw.data() + wpos, data + pos, bytes);
        pos += bytes;
      }
      wpos += count * pixel_bytes;
    }
  }
  out.width = width;
  out.height = height;
  out.rgba8.assign(pixel_count * 4u, 0);
  out.format = "TGA";
  const bool top_origin = (desc & 0x20) != 0;
  const bool right_origin = (desc & 0x10) != 0;
  for (uint32_t row = 0; row < height; ++row) {
    const uint32_t dy = top_origin ? row : (height - 1 - row);
    for (uint32_t col = 0; col < width; ++col) {
      const uint32_t dx = right_origin ? (width - 1 - col) : col;
      const uint8_t* src = raw.data() + (static_cast<size_t>(row) * width + col) * pixel_bytes;
      uint8_t* dst = out.rgba8.data() + (static_cast<size_t>(dy) * width + dx) * 4u;
      if (truecolor) {
        dst[0] = src[2];
        dst[1] = src[1];
        dst[2] = src[0];
        dst[3] = pixel_bytes == 4 ? src[3] : 255;
      } else if (grayscale) {
        dst[0] = dst[1] = dst[2] = src[0];
        dst[3] = pixel_bytes == 2 ? src[1] : 255;
      } else {
        const uint8_t idx = src[0];
        if (idx >= cmap_len) return fail("TGA color map index out of range");
        const uint8_t* entry = cmap + static_cast<size_t>(idx) * cmap_entry_bytes;
        dst[0] = entry[2];
        dst[1] = entry[1];
        dst[2] = entry[0];
        dst[3] = cmap_entry_bytes == 4 ? entry[3] : 255;
      }
    }
  }
  return true;
}

// ---------------------------------------------------------------------------
// BMP decoder (24/32-bit uncompressed / bitfields)
// ---------------------------------------------------------------------------
bool DecodeBmp(const uint8_t* data, size_t size, DecodedImage& out, std::string* error) {
  auto fail = [&](const char* msg) {
    if (error) *error = msg;
    return false;
  };
  if (size < 54 || data[0] != 'B' || data[1] != 'M') return fail("invalid BMP header");
  const uint32_t pixel_offset = Le32(data + 10);
  const uint32_t dib_size = Le32(data + 14);
  if (dib_size < 40 || 14 + dib_size > size) return fail("unsupported BMP DIB header");
  const int32_t width = static_cast<int32_t>(Le32(data + 18));
  const int32_t height_raw = static_cast<int32_t>(Le32(data + 22));
  const uint16_t planes = Le16(data + 26);
  const uint16_t bpp = Le16(data + 28);
  const uint32_t compression = Le32(data + 30);
  if (width <= 0 || height_raw == 0 || width > 8192 || height_raw < -8192 || height_raw > 8192)
    return fail("BMP dimensions out of range");
  if (planes != 1) return fail("unsupported BMP plane count");
  if (bpp != 24 && bpp != 32) return fail("unsupported BMP bit depth (need 24/32)");
  if (compression != 0 && compression != 3) return fail("unsupported BMP compression");
  const uint32_t height = static_cast<uint32_t>(height_raw < 0 ? -height_raw : height_raw);
  const bool top_down = height_raw < 0;
  PixelMasks masks;
  if (bpp == 24) {
    masks.a = 0;
  } else if (compression == 3) {
    if (70 <= size) {
      const uint32_t r = Le32(data + 54);
      const uint32_t g = Le32(data + 58);
      const uint32_t b = Le32(data + 62);
      if (r || g || b) {
        masks.r = r;
        masks.g = g;
        masks.b = b;
        masks.a = Le32(data + 66);
      }
    }
  }
  masks.Prepare();
  const size_t bytes_per_pixel = bpp / 8u;
  const size_t row_stride = ((static_cast<size_t>(width) * bytes_per_pixel + 3) / 4) * 4;
  if (static_cast<uint64_t>(pixel_offset) + static_cast<uint64_t>(row_stride) * height > size)
    return fail("truncated BMP pixel data");
  out.width = static_cast<uint32_t>(width);
  out.height = height;
  out.rgba8.assign(static_cast<size_t>(width) * height * 4u, 0);
  out.format = "BMP";
  bool any_alpha = false;
  for (uint32_t y = 0; y < height; ++y) {
    const uint32_t src_y = top_down ? y : (height - 1 - y);
    const uint8_t* row = data + pixel_offset + static_cast<size_t>(src_y) * row_stride;
    uint8_t* dst = out.rgba8.data() + static_cast<size_t>(y) * width * 4u;
    for (int32_t x = 0; x < width; ++x) {
      if (bpp == 24) {
        dst[x * 4 + 0] = row[x * 3 + 2];
        dst[x * 4 + 1] = row[x * 3 + 1];
        dst[x * 4 + 2] = row[x * 3 + 0];
        dst[x * 4 + 3] = 255;
      } else {
        const uint32_t pixel = Le32(row + x * 4);
        masks.Store(pixel, dst + x * 4);
        if (dst[x * 4 + 3] != 0) any_alpha = true;
      }
    }
  }
  if (bpp == 32 && compression == 0) {
    // BI_RGB 32-bit BMPs conventionally leave the fourth byte reserved/zero; treat all-zero
    // alpha as opaque while preserving genuinely authored alpha.
    if (!any_alpha) {
      for (size_t i = 3; i < out.rgba8.size(); i += 4) out.rgba8[i] = 255;
    }
  }
  return true;
}

bool HasZeroAlphaOnly(const DecodedImage& img) {
  bool any_nonzero = false;
  for (size_t i = 0; i < img.rgba8.size(); ++i) {
    if (img.rgba8[i] != 0) {
      any_nonzero = true;
      break;
    }
  }
  return !any_nonzero;
}

}  // namespace

// ---------------------------------------------------------------------------
// Public CRC helpers
// ---------------------------------------------------------------------------
uint32_t Crc32TexModUpdate(uint32_t crc, const uint8_t* data, size_t size) noexcept {
  if (!data || size == 0) return crc;
  const auto& tab = CrcTable();
  for (size_t i = 0; i < size; ++i) crc = (crc >> 8) ^ tab[(crc ^ data[i]) & 0xFFu];
  return crc;
}

uint32_t Crc32TexMod(const uint8_t* data, size_t size) noexcept {
  return Crc32TexModUpdate(0xFFFFFFFFu, data, size);
}

uint32_t Crc32TexModRows(const uint8_t* data, size_t row_bytes, uint32_t rows,
                         size_t row_pitch) noexcept {
  if (!data || row_bytes == 0 || rows == 0) return 0xFFFFFFFFu;
  uint32_t crc = 0xFFFFFFFFu;
  for (uint32_t y = 0; y < rows; ++y)
    crc = Crc32TexModUpdate(crc, data + static_cast<size_t>(y) * row_pitch, row_bytes);
  return crc;
}

// ---------------------------------------------------------------------------
// Image decoding entry points
// ---------------------------------------------------------------------------
bool DecodeImageBytes(const uint8_t* data, size_t size, const std::string& filename,
                      DecodedImage& out, std::string* error) {
  DecodedImage tmp;
  const std::string ext = ExtensionOf(filename);
  bool ok = false;
  if (size >= 4 && std::memcmp(data, "DDS ", 4) == 0) {
    ok = DecodeDds(data, size, tmp, error);
  } else if (size >= 8 && data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G') {
    ok = DecodePng(data, size, tmp, error);
  } else if (ext == ".bmp" || (size >= 2 && data[0] == 'B' && data[1] == 'M')) {
    ok = DecodeBmp(data, size, tmp, error);
  } else if (ext == ".tga" || ext == ".png" || ext == ".dds" || ext == ".bmp") {
    if (ext == ".png") ok = DecodePng(data, size, tmp, error);
    else if (ext == ".dds") ok = DecodeDds(data, size, tmp, error);
    else if (ext == ".tga") ok = DecodeTga(data, size, tmp, error);
    else ok = DecodeBmp(data, size, tmp, error);
  } else if (ext.empty()) {
    ok = DecodeTga(data, size, tmp, error);
  } else {
    if (error) *error = "unsupported image format '" + ext + "'";
    return false;
  }
  if (!ok || !tmp.Valid()) {
    if (error && error->empty()) *error = "invalid image data";
    return false;
  }
  if (tmp.width > 8192 || tmp.height > 8192) {
    if (error) *error = "decoded image dimensions out of range";
    return false;
  }
  if (HasZeroAlphaOnly(tmp)) {
    if (error) *error = "decoded image is all zero (corrupt or uninitialized)";
    return false;
  }
  out = std::move(tmp);
  return true;
}

bool DecodeImageBytes(const std::vector<uint8_t>& bytes, const std::string& filename,
                      DecodedImage& out, std::string* error) {
  return DecodeImageBytes(bytes.data(), bytes.size(), filename, out, error);
}

// ---------------------------------------------------------------------------
// .tpf archive parser
// ---------------------------------------------------------------------------
bool ParseTpfBytes(const std::vector<uint8_t>& file_bytes, const std::string& mod_id,
                   bool decode_images, ParsedArchive& out, std::string* error) {
  out = ParsedArchive{};
  if (file_bytes.size() < 32) {
    if (error) *error = "file is too small to be a .tpf archive";
    return false;
  }
  // TexMod TPF: XOR every byte with repeating little-endian 0x3FA43FA4 (A4 3F A4 3F).
  static constexpr uint8_t kXor[4] = {0xA4, 0x3F, 0xA4, 0x3F};
  std::vector<uint8_t> zip(file_bytes.size());
  for (size_t i = 0; i < file_bytes.size(); ++i) zip[i] = file_bytes[i] ^ kXor[i & 3u];
  std::vector<ZipEntry> entries;
  std::string zip_error;
  if (!ReadZipDirectory(zip, entries, &zip_error)) {
    if (error) *error = "invalid TexMod ZIP container: " + zip_error;
    return false;
  }
  DefMap def;
  for (const ZipEntry& e : entries) {
    if (Lower(BaseName(e.name)) == "texmod.def") {
      std::vector<uint8_t> def_bytes;
      std::string def_error;
      if (ExtractZipEntry(zip, e, def_bytes, &def_error)) {
        def = ParseTexmodDef(def_bytes);
      } else {
        out.warnings.push_back(mod_id + ": texmod.def: " + def_error);
      }
      break;
    }
  }
  struct Candidate { uint32_t hash; std::string name; };
  std::vector<uint32_t> order;
  std::unordered_map<uint32_t, std::shared_ptr<OverrideTexture>> map;
  std::unordered_set<uint32_t> declared;
  std::unordered_map<std::string, std::shared_ptr<const DecodedImage>> decoded_cache;
  std::unordered_map<std::string, std::string> failed_cache;
  for (const ZipEntry& e : entries) {
    if (!e.name.empty() && e.name.back() == '/') continue;
    if (Lower(BaseName(e.name)) == "texmod.def") continue;
    const std::string full = NormalizeZipPath(e.name);
    const std::string base = BaseName(full);
    std::vector<uint32_t> hashes;
    auto add_hashes = [&](const std::unordered_map<std::string, std::vector<uint32_t>>& m,
                          const std::string& key) {
      if (auto it = m.find(key); it != m.end())
        for (uint32_t h : it->second) AddUnique(hashes, h);
    };
    add_hashes(def.by_full, full);
    add_hashes(def.by_base, base);
    if (hashes.empty()) {
      bool found = false;
      const uint32_t h = HashFromFilename(e.name, found);
      if (found && h != 0) hashes.push_back(h);
    }
    const std::string ext = ExtensionOf(e.name);
    const bool known_image = (ext == ".png" || ext == ".dds" || ext == ".tga" || ext == ".bmp");
    if (hashes.empty()) continue;
    if (!known_image) {
      if (!ext.empty() && (ext == ".jpg" || ext == ".jpeg" || ext == ".tif" || ext == ".tiff" ||
                           ext == ".gif" || ext == ".pcx"))
        out.warnings.push_back(mod_id + ": " + e.name + ": unsupported image format '" + ext + "'");
      continue;
    }
    for (uint32_t h : hashes) {
      declared.insert(h);
      if (std::find(order.begin(), order.end(), h) == order.end()) order.push_back(h);
    }
    if (!decode_images) continue;
    const std::string cache_key = full + "|" + std::to_string(e.crc) + "|" +
                                  std::to_string(e.uncomp_size);
    std::shared_ptr<const DecodedImage> image;
    if (auto cit = decoded_cache.find(cache_key); cit != decoded_cache.end()) {
      image = cit->second;
    } else if (auto fit = failed_cache.find(cache_key); fit != failed_cache.end()) {
      out.warnings.push_back(mod_id + ": " + e.name + ": " + fit->second);
      for (uint32_t h : hashes) map.erase(h);
      continue;
    } else {
      std::vector<uint8_t> bytes;
      std::string extract_error;
      if (!ExtractZipEntry(zip, e, bytes, &extract_error)) {
        failed_cache[cache_key] = extract_error;
        out.warnings.push_back(mod_id + ": " + e.name + ": " + extract_error);
        for (uint32_t h : hashes) map.erase(h);
        continue;
      }
      auto decoded = std::make_shared<DecodedImage>();
      std::string decode_error;
      if (!DecodeImageBytes(bytes, e.name, *decoded, &decode_error)) {
        failed_cache[cache_key] = decode_error;
        out.warnings.push_back(mod_id + ": " + e.name + ": " + decode_error);
        for (uint32_t h : hashes) map.erase(h);
        continue;
      }
      image = std::move(decoded);
      decoded_cache[cache_key] = image;
    }
    for (uint32_t h : hashes) {
      auto ov = std::make_shared<OverrideTexture>();
      ov->hash = h;
      ov->source_width = image->width;
      ov->source_height = image->height;
      ov->mod_id = mod_id;
      ov->name = base;
      ov->format = image->format;
      ov->image = image;
      map[h] = std::move(ov);
    }
  }
  out.unique_texture_count = static_cast<uint32_t>(declared.size());
  for (uint32_t h : order) {
    if (auto it = map.find(h); it != map.end()) out.textures.push_back(it->second);
  }
  return true;
}

bool ParseTpfFile(const std::filesystem::path& path, const std::string& mod_id,
                  bool decode_images, ParsedArchive& out, std::string* error) {
  std::vector<uint8_t> bytes;
  if (!ReadWholeFile(path, bytes)) {
    if (error) *error = "cannot read file";
    return false;
  }
  return ParseTpfBytes(bytes, mod_id, decode_images, out, error);
}

// ---------------------------------------------------------------------------
// Process-wide active override table
// ---------------------------------------------------------------------------
namespace {
struct GlobalState {
  std::mutex lock;
  std::unordered_map<uint32_t, std::shared_ptr<const OverrideTexture>> overrides;
  std::atomic<bool> has_active{false};
  std::atomic<uint32_t> applied{0};
  uint32_t loaded_mods = 0;
};
GlobalState& State() {
  static GlobalState s;
  return s;
}
}  // namespace

void Rebuild(const std::filesystem::path& mods_root,
             const std::vector<std::string>& ordered_tpf_ids,
             const std::unordered_map<std::string, bool>& enabled_overrides,
             std::vector<ModInfo>& out_mods) {
  out_mods.clear();
  out_mods.reserve(ordered_tpf_ids.size());
  std::unordered_map<uint32_t, std::shared_ptr<const OverrideTexture>> fresh;
  for (const std::string& id : ordered_tpf_ids) {
    const auto eit = enabled_overrides.find(id);
    const bool enabled = (eit == enabled_overrides.end()) ? true : eit->second;
    ModInfo info;
    info.id = id;
    info.path = (mods_root / id).string();
    info.name = std::filesystem::path(id).stem().string();
    if (info.name.empty()) info.name = id;
    info.enabled = enabled;
    ParsedArchive parsed;
    std::string parse_error;
    const bool ok = ParseTpfFile(mods_root / id, id, enabled, parsed, &parse_error);
    if (!ok) {
      std::fprintf(stderr, "[tpf] warning: failed to load '%s': %s\n", id.c_str(),
                   parse_error.c_str());
    }
    for (const std::string& w : parsed.warnings)
      std::fprintf(stderr, "[tpf] warning: %s\n", w.c_str());
    info.texture_count = parsed.unique_texture_count;
    if (enabled) {
      info.matched_count = static_cast<uint32_t>(parsed.textures.size());
      info.skipped_count =
          info.texture_count > info.matched_count ? info.texture_count - info.matched_count : 0;
      for (const auto& tex : parsed.textures) {
        if (tex && tex->Valid()) fresh[tex->hash] = tex;
      }
    } else {
      info.matched_count = info.texture_count;
      info.skipped_count = 0;
    }
    out_mods.push_back(std::move(info));
  }
  GlobalState& st = State();
  {
    std::lock_guard lock(st.lock);
    st.overrides = std::move(fresh);
    st.loaded_mods = static_cast<uint32_t>(ordered_tpf_ids.size());
    st.has_active.store(!st.overrides.empty(), std::memory_order_release);
  }
  const Summary sum = GetSummary();
  std::fprintf(stderr, "[tpf] summary: loaded %u .tpf mods, %u active overrides, %u applied\n",
               sum.loaded_mods, sum.active_overrides, sum.applied);
}

void Clear() {
  GlobalState& st = State();
  {
    std::lock_guard lock(st.lock);
    st.overrides.clear();
    st.loaded_mods = 0;
    st.has_active.store(false, std::memory_order_release);
  }
  st.applied.store(0, std::memory_order_relaxed);
}

bool HasActiveOverrides() noexcept {
  return State().has_active.load(std::memory_order_acquire);
}

std::shared_ptr<const OverrideTexture> FindOverride(uint32_t hash) {
  GlobalState& st = State();
  if (hash == 0 || !st.has_active.load(std::memory_order_acquire)) return nullptr;
  std::lock_guard lock(st.lock);
  const auto it = st.overrides.find(hash);
  return it == st.overrides.end() ? nullptr : it->second;
}

Summary GetSummary() {
  GlobalState& st = State();
  Summary s;
  {
    std::lock_guard lock(st.lock);
    s.loaded_mods = st.loaded_mods;
    s.active_overrides = static_cast<uint32_t>(st.overrides.size());
  }
  s.applied = st.applied.load(std::memory_order_relaxed);
  return s;
}

void MarkApplied() noexcept {
  State().applied.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace wos::mods::tpf
