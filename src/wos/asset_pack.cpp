#include "wos/asset_pack.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <vector>

namespace wos::pack {

const char* const kUiTextureNames[] = {
    // Pause header: the honeycomb banner fill, the web backdrop, the shipped wordmark and the
    // character mural (both 512x128, exactly as the game lays them out).
    "ui_hud_pattern_hive",
    "spiderbg",
    "ui_shell_legal_title_en",
    "ui_shell_loading_murals",
    // Panels, selection fills and accents.
    "ui_shell_panel_black_opa",
    "ui_shell_white_opa",
    "ui_shell_red",
    "ui_shell_white",
    "ui_shell_options_1",
    // The 360 button glyph sheets: face buttons, sticks/d-pad, triggers, bumpers.
    "ui_buttons_flat_1",
    "ui_buttons_flat_2",
    "ui_buttons_flat_3",
    "ui_buttons_flat_4",
    // The bitmap UI font: the glyph atlas is a 512x512 DXT5 TEX of the same name.
    "i_positec",
};
const size_t kUiTextureNameCount = sizeof(kUiTextureNames) / sizeof(kUiTextureNames[0]);

const char kUiFontName[] = "i_positec";

const Texture* Atlas::Find(std::string_view name) const {
  const auto it = textures.find(std::string(name));
  return it == textures.end() ? nullptr : &it->second;
}

namespace {

// ---------------------------------------------------------------------------
// Byte order helpers. Everything in these packs is big-endian.
// ---------------------------------------------------------------------------
inline uint16_t Be16(const uint8_t* p) {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}
inline uint32_t Be32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

std::string FourCC(const uint8_t* p) {
  // The four-character code is stored as text in little-endian order inside a big-endian field,
  // so "TEX" arrives as 00 'X' 'E' 'T'.
  std::string text;
  for (int i = 3; i >= 0; --i) {
    const char c = static_cast<char>(p[i]);
    if (c == '\0') {
      break;
    }
    text.push_back(c);
  }
  return text;
}

bool ReadWholeFile(const std::string& path, std::vector<uint8_t>& out) {
  std::FILE* file = std::fopen(path.c_str(), "rb");
  if (file == nullptr) {
    return false;
  }
  std::fseek(file, 0, SEEK_END);
  const long size = std::ftell(file);
  std::fseek(file, 0, SEEK_SET);
  if (size <= 0) {
    std::fclose(file);
    return false;
  }
  out.resize(static_cast<size_t>(size));
  const size_t read = std::fread(out.data(), 1, out.size(), file);
  std::fclose(file);
  return read == out.size();
}

// ---------------------------------------------------------------------------
// LZO1X-1 decompression.
//
// The pack stores each 32-byte-headed NCH block as one LZO1X stream. This is a straight decoder
// for the standard LZO1X instruction set (literal runs, M1/M2/M3/M4 matches); it bounds-checks
// every read against both buffers so a corrupt pack can only fail, never scribble.
//
// Instruction grammar (all counts are 8 bits unless extended by 0x00 runs):
//   literal run   count(t<16)+3 literals, or 15 + 255*n + *ip + 3 when t == 0
//   M1            2 bytes, distance 1 + (t>>2) + (*ip<<2)
//   M2            (t>>5)+2 bytes, t>=64, distance 1 + ((t>>2)&7) + (*ip<<3)
//   M3            (t&31)+2 bytes, 32<=t<64, distance 1 + (le16>>2)
//   M4            (t&7)+2 bytes, 16<=t<32, distance 0x4000 + ((t&8)<<11) + (le16>>2)
// The 3-byte match that follows a literal run uses the M2 distance base (0x0800).
// End of stream is an M4 whose back-reference equals the output cursor.
// ---------------------------------------------------------------------------
constexpr size_t kMax255Count = size_t{1} << 24;

bool Lzo1xDecompress(const uint8_t* in, size_t in_len, uint8_t* out, size_t out_cap,
                     size_t* out_len) {
  const uint8_t* ip = in;
  const uint8_t* const ip_end = in + in_len;
  uint8_t* op = out;
  uint8_t* const op_end = out + out_cap;
  const uint8_t* m_pos = nullptr;
  size_t t = 0;
  size_t next = 0;
  int state = 0;  // 0 = instruction, 4 = a literal run just ended, else trailing literals

  if (in_len < 3) {
    return false;
  }
  // LZO 2.x can prefix the stream with 17,<version>; the classic 1.x streams start straight at
  // an instruction. A leading 17 can never be a valid first instruction, so it is unambiguous.
  if (in_len >= 5 && ip[0] == 17) {
    ip += 2;
  }

  if (*ip > 17) {
    t = static_cast<size_t>(*ip++ - 17);
    if (t < 4) {
      next = t;
      goto match_next;
    }
    goto copy_literals;
  }

  for (;;) {
    if (ip >= ip_end) {
      return false;
    }
    t = *ip++;
    if (t < 16) {
      if (state == 0) {
        if (t == 0) {
          const uint8_t* const ip_last = ip;
          while (ip < ip_end && *ip == 0) {
            ++ip;
          }
          if (ip >= ip_end) {
            return false;
          }
          const size_t zeros = static_cast<size_t>(ip - ip_last);
          if (zeros > kMax255Count) {
            return false;
          }
          t += zeros * 255 + 15 + *ip++;
        }
        t += 3;
      copy_literals:
        if (t > static_cast<size_t>(ip_end - ip) || t > static_cast<size_t>(op_end - op)) {
          return false;
        }
        do {
          *op++ = *ip++;
        } while (--t > 0);
        state = 4;
        continue;
      } else if (state != 4) {
        // M1: always two bytes.
        next = t & 3;
        m_pos = op - 1 - (t >> 2) - (static_cast<size_t>(*ip++) << 2);
        if (m_pos < out || op_end - op < 2) {
          return false;
        }
        op[0] = m_pos[0];
        op[1] = m_pos[1];
        op += 2;
        goto match_next;
      } else {
        // Short match right after a literal run: M2 distance base, three bytes.
        next = t & 3;
        m_pos = op - (1 + 0x0800) - (t >> 2) - (static_cast<size_t>(*ip++) << 2);
        t = 3;
      }
    } else if (t >= 64) {
      next = t & 3;
      m_pos = op - 1 - ((t >> 2) & 7) - (static_cast<size_t>(*ip++) << 3);
      t = (t >> 5) + 1;
    } else if (t >= 32) {
      t = (t & 31) + 2;
      if (t == 2) {
        const uint8_t* const ip_last = ip;
        while (ip < ip_end && *ip == 0) {
          ++ip;
        }
        if (ip >= ip_end) {
          return false;
        }
        const size_t zeros = static_cast<size_t>(ip - ip_last);
        if (zeros > kMax255Count) {
          return false;
        }
        t += zeros * 255 + 31 + *ip++;
        if (ip_end - ip < 2) {
          return false;
        }
      }
      next = static_cast<size_t>(ip[0]) | (static_cast<size_t>(ip[1]) << 8);
      ip += 2;
      m_pos = op - 1 - (next >> 2);
      next &= 3;
    } else {
      if (ip_end - ip < 2) {
        return false;
      }
      next = static_cast<size_t>(ip[0]) | (static_cast<size_t>(ip[1]) << 8);
      m_pos = op - ((t & 8) << 11);
      t = (t & 7) + 2;
      if (t == 2) {
        const uint8_t* const ip_last = ip;
        while (ip < ip_end && *ip == 0) {
          ++ip;
        }
        if (ip >= ip_end) {
          return false;
        }
        const size_t zeros = static_cast<size_t>(ip - ip_last);
        if (zeros > kMax255Count) {
          return false;
        }
        t += zeros * 255 + 7 + *ip++;
        if (ip_end - ip < 2) {
          return false;
        }
        next = static_cast<size_t>(ip[0]) | (static_cast<size_t>(ip[1]) << 8);
      }
      ip += 2;
      m_pos -= next >> 2;
      next &= 3;
      if (m_pos == op) {
        *out_len = static_cast<size_t>(op - out);
        return true;
      }
      m_pos -= 0x4000;
    }

    if (m_pos < out || t > static_cast<size_t>(op_end - op)) {
      return false;
    }
    {
      uint8_t* const oe = op + t;
      op[0] = m_pos[0];
      op[1] = m_pos[1];
      op += 2;
      m_pos += 2;
      while (op < oe) {
        *op++ = *m_pos++;
      }
    }
  match_next:
    state = static_cast<int>(next);
    t = next;
    if (t > static_cast<size_t>(ip_end - ip) || t > static_cast<size_t>(op_end - op)) {
      return false;
    }
    while (t > 0) {
      *op++ = *ip++;
      --t;
    }
  }
}

/** Decompresses the whole XEPACK (a chain of NCH\0 blocks) into `out`. */
bool DecompressPack(const std::vector<uint8_t>& pack, std::vector<uint8_t>& out,
                    std::string& error) {
  size_t offset = 0;
  int blocks = 0;
  while (offset + 32 <= pack.size()) {
    const uint8_t* const h = pack.data() + offset;
    if (std::memcmp(h, "NCH\0", 4) != 0) {
      break;
    }
    const uint32_t compressed = Be32(h + 4);
    const uint32_t decompressed = Be32(h + 12);
    const uint32_t block_end = Be32(h + 24);
    if (compressed == 0 || decompressed == 0 || block_end == 0 || block_end > pack.size() - offset) {
      error = "NCH block geometry is inconsistent";
      return false;
    }
    const size_t compressed_start = offset + (block_end - compressed);
    if (compressed_start + compressed > offset + block_end) {
      error = "NCH block overlaps its own header";
      return false;
    }
    const size_t at = out.size();
    if (at + decompressed > (size_t{512} << 20)) {
      error = "the pack expands past 512 MB";
      return false;
    }
    out.resize(at + decompressed);
    size_t written = 0;
    if (!Lzo1xDecompress(pack.data() + compressed_start, compressed, out.data() + at, decompressed,
                         &written) ||
        written != decompressed) {
      error = "LZO1X block " + std::to_string(blocks) + " did not decompress to its declared size";
      return false;
    }
    ++blocks;
    offset += block_end;
    while (offset < pack.size() && pack[offset] == 0xA1) {
      ++offset;
    }
  }
  if (blocks == 0) {
    error = "no NCH blocks found";
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// APKF: the flat multi-component archive the pack embeds (resource type 25).
// ---------------------------------------------------------------------------
struct ApkfComponent {
  std::string fourcc;
  size_t base = 0;    // where this component's data region starts
  size_t size = 0;    // its declared size
  int64_t cursor = 0; // running read offset shared by every file in the archive
};

struct ApkfFile {
  std::string name;
  std::string table;                             // the four-character table the file belongs to
  std::vector<std::pair<size_t, size_t>> spans;  // component data spans, in component order
};

struct Apkf {
  std::vector<ApkfComponent> components;
  std::vector<ApkfFile> files;
};

/** Reads `size` bytes for one component, honouring the per-component alignment. */
bool ApkfRead(size_t length, ApkfComponent& component, uint32_t align_raw, size_t size,
              std::pair<size_t, size_t>& span) {
  const int64_t align = static_cast<int64_t>(align_raw & 0xFFFFFFu);
  int64_t pos = component.cursor;
  if (align > 0) {
    pos = ((pos - 1) + align) & ~(align - 1);
  } else {
    pos = 0;
  }
  if (pos < 0 || size > length) {
    return false;
  }
  const size_t start = component.base + static_cast<size_t>(pos);
  if (start > length || size > length - start) {
    return false;
  }
  component.cursor = pos + static_cast<int64_t>(size);
  span = {start, start + size};
  return true;
}

bool ParseApkf(const uint8_t* data, size_t length, Apkf& archive, std::string& error) {
  if (length < 28 || std::memcmp(data, "APKF", 4) != 0) {
    error = "the resource is not an APKF archive";
    return false;
  }
  const uint32_t component_count = Be32(data + 16);
  const uint32_t component_table = Be32(data + 20);
  if (component_count == 0 || component_count > 32) {
    error = "the APKF component table is odd";
    return false;
  }
  // The table pointer is relative to the end of its own 20-byte preamble.
  size_t entry = static_cast<size_t>(component_table) + 20;
  for (uint32_t i = 0; i < component_count; ++i) {
    if (entry + 24 > length) {
      error = "the APKF component table is truncated";
      return false;
    }
    ApkfComponent component;
    component.fourcc = FourCC(data + entry);
    component.size = Be32(data + entry + 16);
    const size_t offset = Be32(data + entry + 20);
    component.base = entry + 20 + offset;
    if (component.base > length) {
      error = "an APKF component points outside the archive";
      return false;
    }
    archive.components.push_back(std::move(component));
    entry += 24;
  }

  size_t table = 28;
  while (table + 20 <= length) {
    const uint32_t file_table_type = Be32(data + table);
    if (file_table_type == 0) {
      break;
    }
    const std::string table_name = FourCC(data + table);
    const uint32_t active = Be32(data + table + 8);
    const uint32_t header_table = Be32(data + table + 12);
    const uint32_t header_count = Be32(data + table + 16);
    if (active > archive.components.size()) {
      error = "an APKF file table claims more components than the archive has";
      return false;
    }
    const size_t align_at = table + 20;
    const size_t next_table = align_at + 4 * archive.components.size();
    if (next_table > length) {
      error = "an APKF file table is truncated";
      return false;
    }
    size_t header = table + 12 + header_table;
    for (uint32_t f = 0; f < header_count; ++f) {
      if (header + 8 > length) {
        error = "an APKF file header is truncated";
        return false;
      }
      const uint32_t name_offset = Be32(data + header);
      const size_t sizes_at = header + 8;
      if (sizes_at + 4 * active > length) {
        error = "an APKF file header is truncated";
        return false;
      }
      ApkfFile file;
      file.table = table_name;
      const size_t name_at = header + name_offset;
      if (name_at < length) {
        size_t end = name_at;
        while (end < length && data[end] != 0 && end - name_at < 128) {
          ++end;
        }
        file.name.assign(reinterpret_cast<const char*>(data + name_at), end - name_at);
      }
      file.spans.reserve(active);
      for (uint32_t c = 0; c < active; ++c) {
        const uint32_t size = Be32(data + sizes_at + 4 * c);
        const uint32_t align = Be32(data + align_at + 4 * c);
        std::pair<size_t, size_t> span{0, 0};
        if (!ApkfRead(length, archive.components[c], align, size, span)) {
          error = "an APKF component read ran past the archive";
          return false;
        }
        file.spans.push_back(span);
      }
      archive.files.push_back(std::move(file));
      header = sizes_at + 4 * active;
    }
    table = next_table;
  }
  if (archive.files.empty()) {
    error = "the APKF archive lists no files";
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// TEX: an Xbox 360 fetch constant followed by Xenos-tiled DXT data.
// ---------------------------------------------------------------------------
struct Fetch {
  bool tiled = false;
  uint32_t pitch = 0;   // in 32-texel units
  uint32_t format = 0;  // Xenos texture format id
  uint32_t endian = 0;  // 1 = 16-bit words byte-swapped
  uint32_t width = 0;
  uint32_t height = 0;
};

bool ParseFetch(const uint8_t* header, size_t length, Fetch& fetch) {
  if (length < 0x48) {
    return false;
  }
  const uint32_t d0 = Be32(header + 0x30);
  const uint32_t d1 = Be32(header + 0x34);
  const uint32_t d2 = Be32(header + 0x38);
  fetch.tiled = ((d0 >> 31) & 1) != 0;
  fetch.pitch = (d0 >> 22) & 0x1FF;
  fetch.format = d1 & 0x3F;
  fetch.endian = (d1 >> 6) & 3;
  fetch.width = (d2 & 0x1FFF) + 1;
  fetch.height = ((d2 >> 13) & 0x1FFF) + 1;
  return fetch.width <= 4096 && fetch.height <= 4096;
}

/** The Xenos 2D tiled address of a block, as bytes into the texture's base level. */
uint32_t TiledBlockOffset(uint32_t bx, uint32_t by, uint32_t pitch_blocks, uint32_t block_log2) {
  const uint32_t outer_blocks = (((by >> 5) * (pitch_blocks >> 5)) + (bx >> 5)) << 6;
  const uint32_t inner_blocks = (((by >> 1) & 7) << 3) | (bx & 7);
  const uint32_t outer_inner = (outer_blocks | inner_blocks) << block_log2;
  const uint32_t bank = (by >> 4) & 1;
  const uint32_t pipe = ((bx >> 3) & 3) ^ (((by >> 3) & 1) << 1);
  const uint32_t y_lsb = by & 1;
  return ((y_lsb << 4) | (pipe << 6) | (bank << 11)) | (outer_inner & 0xF) |
         (((outer_inner >> 4) & 1) << 5) | (((outer_inner >> 5) & 7) << 8) |
         ((outer_inner >> 8) << 12);
}

void Expand565(uint16_t color, uint8_t& r, uint8_t& g, uint8_t& b) {
  r = static_cast<uint8_t>(((color >> 11) & 31) * 255 / 31);
  g = static_cast<uint8_t>(((color >> 5) & 63) * 255 / 63);
  b = static_cast<uint8_t>((color & 31) * 255 / 31);
}

/** Decodes one 4x4 block into row-major RGBA. */
void DecodeBlock(const uint8_t* block, bool dxt5, bool swap16, uint8_t* pixels) {
  uint8_t alpha_table[8] = {0, 0, 0, 0, 0, 0, 0, 255};
  uint32_t alpha_bits = 0;
  const uint8_t* color = block;
  if (dxt5) {
    color = block + 8;
    const uint8_t a0 = swap16 ? block[1] : block[0];
    const uint8_t a1 = swap16 ? block[0] : block[1];
    alpha_table[0] = a0;
    alpha_table[1] = a1;
    if (a0 > a1) {
      for (int i = 0; i < 6; ++i) {
        alpha_table[2 + i] = static_cast<uint8_t>(((6 - i) * a0 + (1 + i) * a1) / 7);
      }
    } else {
      for (int i = 0; i < 4; ++i) {
        alpha_table[2 + i] = static_cast<uint8_t>(((4 - i) * a0 + (1 + i) * a1) / 5);
      }
    }
    for (int i = 0; i < 6; ++i) {
      alpha_bits |= static_cast<uint32_t>(block[2 + i]) << (8 * i);
    }
  }

  uint16_t c0 = 0;
  uint16_t c1 = 0;
  uint32_t indices = 0;
  if (swap16) {
    c0 = Be16(color);
    c1 = Be16(color + 2);
    indices = Be32(color + 4);
  } else {
    c0 = static_cast<uint16_t>(color[0] | (color[1] << 8));
    c1 = static_cast<uint16_t>(color[2] | (color[3] << 8));
    indices = static_cast<uint32_t>(color[4]) | (static_cast<uint32_t>(color[5]) << 8) |
              (static_cast<uint32_t>(color[6]) << 16) | (static_cast<uint32_t>(color[7]) << 24);
  }
  uint8_t palette[4][3];
  Expand565(c0, palette[0][0], palette[0][1], palette[0][2]);
  Expand565(c1, palette[1][0], palette[1][1], palette[1][2]);
  for (int k = 0; k < 3; ++k) {
    palette[2][k] = static_cast<uint8_t>((palette[0][k] + palette[1][k]) / 2);
    palette[3][k] = c0 > c1 ? static_cast<uint8_t>((palette[0][k] + 2 * palette[1][k]) / 3)
                            : static_cast<uint8_t>(0);
  }
  for (int i = 0; i < 16; ++i) {
    const uint32_t code = (indices >> (2 * i)) & 3;
    uint8_t* const out = pixels + i * 4;
    out[0] = palette[code][0];
    out[1] = palette[code][1];
    out[2] = palette[code][2];
    if (dxt5) {
      out[3] = alpha_table[(alpha_bits >> (3 * i)) & 7];
    } else {
      out[3] = (code == 3 && c0 <= c1) ? 0 : 255;
    }
  }
}

bool DecodeTexture(const uint8_t* header, size_t header_length, const uint8_t* data,
                   size_t data_length, Texture& texture, std::string& error) {
  Fetch fetch;
  if (!ParseFetch(header, header_length, fetch)) {
    error = "the TEX fetch constant is unreadable";
    return false;
  }
  const bool dxt5 = fetch.format == 20;   // DXT4/5 (alpha block + colour block)
  const bool dxt1 = fetch.format == 18;   // DXT1
  if (!dxt1 && !dxt5) {
    error = "the TEX uses unsupported Xenos format " + std::to_string(fetch.format);
    return false;
  }
  const uint32_t block_bytes = dxt5 ? 16u : 8u;
  const uint32_t block_log2 = dxt5 ? 4u : 3u;
  const uint32_t blocks_x = (fetch.width + 3) / 4;
  const uint32_t blocks_y = (fetch.height + 3) / 4;
  const uint32_t pitch_blocks = std::max(fetch.pitch * 8u, 32u);
  if (data_length == 0) {
    error = "the TEX has no pixel data";
    return false;
  }

  texture.width = static_cast<int>(fetch.width);
  texture.height = static_cast<int>(fetch.height);
  texture.rgba.assign(static_cast<size_t>(fetch.width) * fetch.height * 4, 0);
  const bool swap16 = fetch.endian == 1;
  uint8_t block_pixels[16][4];
  for (uint32_t by = 0; by < blocks_y; ++by) {
    for (uint32_t bx = 0; bx < blocks_x; ++bx) {
      size_t offset = 0;
      if (fetch.tiled) {
        offset = TiledBlockOffset(bx, by, pitch_blocks, block_log2);
      } else {
        offset = (static_cast<size_t>(by) * blocks_x + bx) * block_bytes;
      }
      if (offset + block_bytes > data_length) {
        // Running past the stored level only happens for the padded tail of an allocation; the
        // remaining blocks stay transparent.
        continue;
      }
      DecodeBlock(data + offset, dxt5, swap16, &block_pixels[0][0]);
      for (uint32_t py = 0; py < 4; ++py) {
        const uint32_t y = by * 4 + py;
        if (y >= fetch.height) {
          break;
        }
        for (uint32_t px = 0; px < 4; ++px) {
          const uint32_t x = bx * 4 + px;
          if (x >= fetch.width) {
            break;
          }
          uint8_t* const dst = texture.rgba.data() + (static_cast<size_t>(y) * fetch.width + x) * 4;
          const uint8_t* const src = block_pixels[py * 4 + px];
          dst[0] = src[0];
          dst[1] = src[1];
          dst[2] = src[2];
          dst[3] = src[3];
        }
      }
    }
  }
  return true;
}

// ---------------------------------------------------------------------------
// FONT: a 0x40-byte preamble, one 28-byte metric record per glyph, then one 4-float UV rect per
// glyph (the padded cell). Records are ordered by character code, starting at U+0020.
// ---------------------------------------------------------------------------
bool ParseFont(const uint8_t* data, size_t length, Font& font, std::string& error) {
  if (length < 0x40 + 44) {
    error = "the FONT resource is too short";
    return false;
  }
  const size_t count = (length - 0x40) / 44;
  if (count < 32 || count > 4096) {
    error = "the FONT glyph count is implausible (" + std::to_string(count) + ")";
    return false;
  }
  font.glyphs.resize(count);
  float top = 1e9f;
  for (size_t i = 0; i < count; ++i) {
    const uint8_t* const record = data + 0x40 + i * 28;
    Glyph& glyph = font.glyphs[i];
    glyph.x = static_cast<float>(Be32(record + 0));
    glyph.y = static_cast<float>(Be32(record + 4));
    glyph.w = static_cast<float>(Be32(record + 8));
    glyph.h = static_cast<float>(Be32(record + 12));
    // Record y is the atlas position of the ink; the sixth word is where that ink sits inside its
    // text row, and the seventh is the pen advance.
    glyph.y_offset = static_cast<float>(Be32(record + 20));
    glyph.advance = static_cast<float>(Be32(record + 24));
    if (glyph.w <= 0.0f || glyph.advance <= 0.0f || glyph.y_offset > 4096.0f) {
      glyph.w = 0.0f;  // a hole in the atlas: mark it as missing
      continue;
    }
    top = std::min(top, glyph.y_offset);
  }
  if (top > 1e8f) {
    error = "the FONT has no usable glyphs";
    return false;
  }

  // Every glyph row is laid out identically, so the baseline is where most cells of a row end;
  // descenders reach below it.
  int histogram[1024] = {0};
  for (const Glyph& glyph : font.glyphs) {
    if (glyph.w <= 0.0f) {
      continue;
    }
    const int bucket = static_cast<int>(glyph.y_offset + glyph.h);
    if (bucket >= 4 && bucket < 1024) {
      ++histogram[bucket];
    }
  }
  int baseline = 0;
  int best = 0;
  for (int i = 0; i < 1024; ++i) {
    // Ties go to the lower edge: digits and capitals overshoot their nominal base by a pixel.
    if (histogram[i] >= best) {
      best = histogram[i];
      baseline = i;
    }
  }
  if (best == 0) {
    error = "the FONT has no usable glyph cells";
    return false;
  }
  // The preamble carries the line height the engine spaces its rows with (0x24); trust it when it
  // is in a sane range and fall back to the band's own extent otherwise.
  const uint32_t declared_line = Be32(data + 0x24);
  font.top = top;
  font.baseline = static_cast<float>(baseline);
  font.line_height = (declared_line >= 8 && declared_line <= 256)
                         ? static_cast<float>(declared_line)
                         : static_cast<float>(baseline);
  return true;
}

// ---------------------------------------------------------------------------
// Cache: one file holding every decoded texture and the glyph table.
// ---------------------------------------------------------------------------
constexpr uint32_t kCacheMagic = 0x57554941u;  // "WUIA"
constexpr uint32_t kCacheVersion = 2;

struct CacheKey {
  uint64_t pack_size = 0;
  uint64_t pack_time = 0;
  bool operator==(const CacheKey& other) const {
    return pack_size == other.pack_size && pack_time == other.pack_time;
  }
};

template <typename T>
void Put(std::vector<uint8_t>& out, const T& value) {
  const uint8_t* bytes = reinterpret_cast<const uint8_t*>(&value);
  out.insert(out.end(), bytes, bytes + sizeof(T));
}

template <typename T>
bool Take(const std::vector<uint8_t>& in, size_t& at, T& value) {
  if (at + sizeof(T) > in.size()) {
    return false;
  }
  std::memcpy(&value, in.data() + at, sizeof(T));
  at += sizeof(T);
  return true;
}

bool TakeString(const std::vector<uint8_t>& in, size_t& at, std::string& text) {
  uint32_t length = 0;
  if (!Take(in, at, length) || length > 256 || at + length > in.size()) {
    return false;
  }
  text.assign(reinterpret_cast<const char*>(in.data() + at), length);
  at += length;
  return true;
}

void SerializeAtlas(const Atlas& atlas, const CacheKey& key, std::vector<uint8_t>& out) {
  Put(out, kCacheMagic);
  Put(out, kCacheVersion);
  Put(out, key.pack_size);
  Put(out, key.pack_time);
  Put(out, static_cast<uint32_t>(atlas.missing.size()));
  for (const std::string& name : atlas.missing) {
    Put(out, static_cast<uint32_t>(name.size()));
    out.insert(out.end(), name.begin(), name.end());
  }
  Put(out, static_cast<uint32_t>(atlas.textures.size()));
  for (const auto& entry : atlas.textures) {
    Put(out, static_cast<uint32_t>(entry.first.size()));
    out.insert(out.end(), entry.first.begin(), entry.first.end());
    Put(out, static_cast<int32_t>(entry.second.width));
    Put(out, static_cast<int32_t>(entry.second.height));
    out.insert(out.end(), entry.second.rgba.begin(), entry.second.rgba.end());
  }
  Put(out, static_cast<uint32_t>(atlas.has_font ? 1 : 0));
  if (atlas.has_font) {
    Put(out, static_cast<uint32_t>(atlas.font.atlas.size()));
    out.insert(out.end(), atlas.font.atlas.begin(), atlas.font.atlas.end());
    Put(out, atlas.font.line_height);
    Put(out, atlas.font.top);
    Put(out, atlas.font.baseline);
    Put(out, static_cast<uint32_t>(atlas.font.glyphs.size()));
    for (const Glyph& glyph : atlas.font.glyphs) {
      Put(out, glyph.x);
      Put(out, glyph.y);
      Put(out, glyph.w);
      Put(out, glyph.h);
      Put(out, glyph.y_offset);
      Put(out, glyph.advance);
    }
  }
}

bool DeserializeAtlas(const std::vector<uint8_t>& in, const CacheKey& key, Atlas& atlas) {
  size_t at = 0;
  uint32_t magic = 0;
  uint32_t version = 0;
  CacheKey stored;
  if (!Take(in, at, magic) || !Take(in, at, version) || !Take(in, at, stored.pack_size) ||
      !Take(in, at, stored.pack_time)) {
    return false;
  }
  if (magic != kCacheMagic || version != kCacheVersion || !(stored == key)) {
    return false;
  }
  uint32_t missing_count = 0;
  if (!Take(in, at, missing_count) || missing_count > 64) {
    return false;
  }
  atlas.missing.reserve(missing_count);
  for (uint32_t i = 0; i < missing_count; ++i) {
    std::string name;
    if (!TakeString(in, at, name)) {
      return false;
    }
    atlas.missing.push_back(std::move(name));
  }
  uint32_t texture_count = 0;
  if (!Take(in, at, texture_count) || texture_count > 64) {
    return false;
  }
  for (uint32_t i = 0; i < texture_count; ++i) {
    std::string name;
    int32_t width = 0;
    int32_t height = 0;
    if (!TakeString(in, at, name) || !Take(in, at, width) || !Take(in, at, height) || width <= 0 ||
        height <= 0 || width > 4096 || height > 4096) {
      return false;
    }
    const size_t bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
    if (at + bytes > in.size()) {
      return false;
    }
    Texture texture;
    texture.width = width;
    texture.height = height;
    texture.rgba.assign(in.begin() + static_cast<std::ptrdiff_t>(at),
                        in.begin() + static_cast<std::ptrdiff_t>(at + bytes));
    at += bytes;
    atlas.textures.emplace(std::move(name), std::move(texture));
  }
  uint32_t has_font = 0;
  if (!Take(in, at, has_font)) {
    return false;
  }
  if (has_font != 0) {
    uint32_t glyph_count = 0;
    if (!TakeString(in, at, atlas.font.atlas) || !Take(in, at, atlas.font.line_height) ||
        !Take(in, at, atlas.font.top) || !Take(in, at, atlas.font.baseline) ||
        !Take(in, at, glyph_count) || glyph_count > 4096) {
      return false;
    }
    atlas.font.glyphs.resize(glyph_count);
    for (Glyph& glyph : atlas.font.glyphs) {
      if (!Take(in, at, glyph.x) || !Take(in, at, glyph.y) || !Take(in, at, glyph.w) ||
          !Take(in, at, glyph.h) || !Take(in, at, glyph.y_offset) ||
          !Take(in, at, glyph.advance)) {
        return false;
      }
    }
    atlas.has_font = true;
  }
  return !atlas.textures.empty();
}

bool WriteCacheFile(const std::string& path, const std::vector<uint8_t>& bytes) {
  const std::string temporary = path + ".tmp";
  std::FILE* file = std::fopen(temporary.c_str(), "wb");
  if (file == nullptr) {
    return false;
  }
  const size_t written = std::fwrite(bytes.data(), 1, bytes.size(), file);
  std::fclose(file);
  if (written != bytes.size()) {
    std::remove(temporary.c_str());
    return false;
  }
  std::error_code ec;
  std::filesystem::rename(temporary, path, ec);
  if (ec) {
    std::remove(temporary.c_str());
    return false;
  }
  return true;
}

bool FindFile(const Apkf& archive, std::string_view table, std::string_view name,
              const ApkfFile*& file_out) {
  for (const ApkfFile& file : archive.files) {
    if (std::string_view(file.name) == name && std::string_view(file.table) == table) {
      file_out = &file;
      return true;
    }
  }
  return false;
}

}  // namespace

std::shared_ptr<const Atlas> LoadUiAtlas(const std::string& game_root, const std::string& cache_dir,
                                         std::string* error) {
  auto fail = [error](std::string text) -> std::shared_ptr<const Atlas> {
    if (error != nullptr) {
      *error = std::move(text);
    }
    return nullptr;
  };
  if (game_root.empty()) {
    return fail("the game folder is unknown");
  }
  std::error_code ec;
  const std::filesystem::path pack_path =
      std::filesystem::path(game_root) / "game" / "packs" / "GAME.XEPACK";
  const uintmax_t pack_size = std::filesystem::file_size(pack_path, ec);
  if (ec || pack_size == 0) {
    return fail("game/packs/GAME.XEPACK is missing");
  }
  const auto pack_time = std::filesystem::last_write_time(pack_path, ec);
  CacheKey key;
  key.pack_size = static_cast<uint64_t>(pack_size);
  key.pack_time = ec ? 0 : static_cast<uint64_t>(pack_time.time_since_epoch().count());

  std::filesystem::path cache_path;
  if (!cache_dir.empty()) {
    cache_path = std::filesystem::path(cache_dir) / "ui_atlas_v2.bin";
    std::vector<uint8_t> cached;
    if (ReadWholeFile(cache_path.string(), cached)) {
      auto atlas = std::make_shared<Atlas>();
      if (DeserializeAtlas(cached, key, *atlas)) {
        return atlas;
      }
    }
  }

  std::vector<uint8_t> pack;
  if (!ReadWholeFile(pack_path.string(), pack)) {
    return fail("GAME.XEPACK could not be read");
  }
  std::vector<uint8_t> stream;
  std::string decompress_error;
  if (!DecompressPack(pack, stream, decompress_error)) {
    return fail("GAME.XEPACK: " + decompress_error);
  }
  pack.clear();
  pack.shrink_to_fit();

  // Walk the resource directory (0x40, 44-byte records) for the embedded APKF archive.
  const uint8_t* apkf = nullptr;
  size_t apkf_size = 0;
  size_t apkf_offset = 0;
  for (size_t at = 0x40; at + 28 <= stream.size(); at += 4) {
    const uint32_t type = Be32(stream.data() + at + 4);
    if (type != 25) {
      continue;
    }
    const uint32_t offset = Be32(stream.data() + at + 8);
    const uint32_t size = Be32(stream.data() + at + 12);
    if (offset < 0x800 || size < 1024 || size != Be32(stream.data() + at + 16) ||
        Be32(stream.data() + at + 20) != 0 || offset + size > stream.size()) {
      continue;
    }
    if (std::memcmp(stream.data() + offset, "APKF", 4) != 0) {
      continue;
    }
    if (size > apkf_size) {
      apkf = stream.data() + offset;
      apkf_size = size;
      apkf_offset = offset;
    }
  }
  if (apkf == nullptr) {
    return fail("GAME.XEPACK has no APKF archive");
  }

  Apkf archive;
  std::string apkf_error;
  if (!ParseApkf(apkf, apkf_size, archive, apkf_error)) {
    return fail("GAME.XEPACK: " + apkf_error);
  }

  const uint8_t* const apkf_data = stream.data() + apkf_offset;
  auto atlas = std::make_shared<Atlas>();
  for (size_t i = 0; i < kUiTextureNameCount; ++i) {
    const char* const name = kUiTextureNames[i];
    const ApkfFile* file = nullptr;
    if (!FindFile(archive, "TEX", name, file) || file->spans.size() < 2) {
      atlas->missing.emplace_back(name);
      continue;
    }
    // A TEX file carries two components: the 132-byte resource header (fetch constant, hashes) and
    // the pixel payload.
    const auto header_span = file->spans[0];
    const auto data_span = file->spans[1];
    Texture texture;
    std::string texture_error;
    if (!DecodeTexture(apkf_data + header_span.first, header_span.second - header_span.first,
                       apkf_data + data_span.first, data_span.second - data_span.first, texture,
                       texture_error)) {
      atlas->missing.emplace_back(name);
      continue;
    }
    atlas->textures.emplace(name, std::move(texture));
  }

  const ApkfFile* font_file = nullptr;
  if (atlas->Find(kUiFontName) != nullptr && FindFile(archive, "FONT", kUiFontName, font_file) &&
      !font_file->spans.empty()) {
    const auto span = font_file->spans[0];
    Font parsed;
    std::string font_error;
    if (ParseFont(apkf_data + span.first, span.second - span.first, parsed, font_error)) {
      parsed.atlas = kUiFontName;
      atlas->font = std::move(parsed);
      atlas->has_font = true;
    }
  }

  if (atlas->textures.empty()) {
    return fail("GAME.XEPACK: no UI texture decoded");
  }  if (!cache_path.empty()) {
    std::vector<uint8_t> bytes;
    SerializeAtlas(*atlas, key, bytes);
    std::filesystem::create_directories(cache_path.parent_path(), ec);
    if (!WriteCacheFile(cache_path.string(), bytes)) {
      // A read-only cache folder is not fatal; the atlas just costs a decompression every launch.
    }
  }
  return atlas;
}

bool DecompressXepackFile(const std::string& path, std::vector<uint8_t>& out, std::string* error) {
  std::vector<uint8_t> pack;
  if (!ReadWholeFile(path, pack)) {
    if (error != nullptr) {
      *error = "could not read " + path;
    }
    return false;
  }
  std::string err;
  if (!DecompressPack(pack, out, err)) {
    if (error != nullptr) {
      *error = err;
    }
    return false;
  }
  return true;
}

bool ScanXepackTextures(const std::vector<uint8_t>& stream, std::vector<RawTextureEntry>& out) {
  out.clear();
  if (stream.size() < 0x80) {
    return false;
  }
  const uint8_t* apkf = nullptr;
  size_t apkf_size = 0;
  size_t apkf_offset = 0;
  for (size_t at = 0x40; at + 28 <= stream.size(); at += 4) {
    const uint32_t type = Be32(stream.data() + at + 4);
    if (type != 25) {
      continue;
    }
    const uint32_t offset = Be32(stream.data() + at + 8);
    const uint32_t size = Be32(stream.data() + at + 12);
    if (offset < 0x800 || size < 1024 || size != Be32(stream.data() + at + 16) ||
        Be32(stream.data() + at + 20) != 0 || offset + size > stream.size()) {
      continue;
    }
    if (std::memcmp(stream.data() + offset, "APKF", 4) != 0) {
      continue;
    }
    if (size > apkf_size) {
      apkf = stream.data() + offset;
      apkf_size = size;
      apkf_offset = offset;
    }
  }
  if (apkf == nullptr) {
    return false;
  }
  Apkf archive;
  std::string apkf_error;
  if (!ParseApkf(apkf, apkf_size, archive, apkf_error)) {
    return false;
  }
  const uint8_t* const apkf_data = stream.data() + apkf_offset;
  for (const ApkfFile& file : archive.files) {
    if (file.table != "TEX" || file.spans.size() < 2) {
      continue;
    }
    const auto header_span = file.spans[0];
    const auto data_span = file.spans[1];
    if (header_span.second < header_span.first || data_span.second <= data_span.first) {
      continue;
    }
    Fetch fetch;
    if (!ParseFetch(apkf_data + header_span.first, header_span.second - header_span.first, fetch)) {
      continue;
    }
    RawTextureEntry entry;
    entry.name = file.name;
    entry.header = apkf_data + header_span.first;
    entry.header_size = header_span.second - header_span.first;
    entry.data = apkf_data + data_span.first;
    entry.data_size = data_span.second - data_span.first;
    entry.width = fetch.width;
    entry.height = fetch.height;
    entry.format = fetch.format;
    entry.pitch = fetch.pitch;
    entry.tiled = fetch.tiled;
    entry.endian = fetch.endian;
    out.push_back(std::move(entry));
  }
  return !out.empty();
}

}  // namespace wos::pack
