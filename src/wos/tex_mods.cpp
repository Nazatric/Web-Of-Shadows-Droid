#include "wos/tex_mods.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include <zlib.h>

#include "wos/asset_pack.h"
#include "wos/tpf_loader.h"

namespace wos::mods {

namespace {

// ---------------------------------------------------------------------------
// Little-endian & string helpers
// ---------------------------------------------------------------------------
inline uint16_t Le16(const uint8_t* p) noexcept {
  return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

inline uint32_t Le32(const uint8_t* p) noexcept {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

std::string ToLower(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (unsigned char c : s) {
    out.push_back(static_cast<char>(std::tolower(c)));
  }
  return out;
}

std::string ToUpper(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (unsigned char c : s) {
    out.push_back(static_cast<char>(std::toupper(c)));
  }
  return out;
}

bool EndsWithInsensitive(std::string_view s, std::string_view suffix) {
  if (s.size() < suffix.size()) {
    return false;
  }
  return ToLower(s.substr(s.size() - suffix.size())) == ToLower(suffix);
}

std::string BasenameOf(std::string_view path) {
  const size_t pos = path.find_last_of("/\\");
  return pos == std::string_view::npos ? std::string(path) : std::string(path.substr(pos + 1));
}

bool ReadWholeFile(const std::filesystem::path& path, std::vector<uint8_t>& out) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) {
    return false;
  }
  std::fseek(f, 0, SEEK_END);
  const long sz = std::ftell(f);
  std::fseek(f, 0, SEEK_SET);
  if (sz <= 0) {
    std::fclose(f);
    return false;
  }
  out.resize(static_cast<size_t>(sz));
  const size_t got = std::fread(out.data(), 1, out.size(), f);
  std::fclose(f);
  return got == out.size();
}

// Extracts a string value for `"key": "value"` from a small JSON metadata file (`mod.wosmeta`).
std::string JsonStringField(std::string_view json, std::string_view key) {
  const std::string needle = "\"" + std::string(key) + "\"";
  size_t pos = json.find(needle);
  if (pos == std::string_view::npos) {
    return {};
  }
  pos += needle.size();
  while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' ||
                               json[pos] == '\n')) {
    ++pos;
  }
  if (pos >= json.size() || json[pos] != ':') {
    return {};
  }
  ++pos;
  while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' ||
                               json[pos] == '\n')) {
    ++pos;
  }
  if (pos >= json.size() || json[pos] != '"') {
    return {};
  }
  ++pos;
  std::string out;
  while (pos < json.size()) {
    const char c = json[pos++];
    if (c == '\\' && pos < json.size()) {
      const char esc = json[pos++];
      switch (esc) {
        case '"':
          out.push_back('"');
          break;
        case '\\':
          out.push_back('\\');
          break;
        case 'n':
          out.push_back('\n');
          break;
        case 'r':
          out.push_back('\r');
          break;
        case 't':
          out.push_back('\t');
          break;
        default:
          out.push_back(esc);
          break;
      }
    } else if (c == '"') {
      break;
    } else {
      out.push_back(c);
    }
  }
  return out;
}

// Parses PC texture resource short name from filenames like:
//   "0xEC7B3775.spiderman_redsuit_tex1_dif.wrap.wrap.tex" -> "spiderman_redsuit_tex1_dif"
std::string ShortTexNameFromEntry(std::string_view entry_path, uint32_t* hash_out = nullptr) {
  std::string base = BasenameOf(entry_path);
  std::string_view sv = base;
  if (sv.size() > 11 && sv[0] == '0' && (sv[1] == 'x' || sv[1] == 'X')) {
    const size_t dot = sv.find('.');
    if (dot != std::string_view::npos && dot > 2) {
      if (hash_out != nullptr) {
        unsigned long val = 0;
        if (std::sscanf(std::string(sv.substr(2, dot - 2)).c_str(), "%lx", &val) == 1) {
          *hash_out = static_cast<uint32_t>(val);
        }
      }
      sv = sv.substr(dot + 1);
    }
  }
  // Strip trailing .wrap / .tex extensions.
  while (true) {
    if (EndsWithInsensitive(sv, ".tex")) {
      sv.remove_suffix(4);
    } else if (EndsWithInsensitive(sv, ".wrap")) {
      sv.remove_suffix(5);
    } else {
      break;
    }
  }
  return ToLower(sv);
}

// Extracts source pack name (e.g. "MEGACITY", "GAME") from a PC mod entry path like:
//   "Mod/MEGACITY/_F029.0xEE185533.MEGACITY.pcapk/0xEC7B3775.spiderman_redsuit_tex1_dif.wrap.wrap.tex"
std::string PackNameFromEntry(std::string_view entry_path) {
  std::string upper = ToUpper(entry_path);
  const size_t pcapk = upper.find(".PCAPK");
  if (pcapk != std::string::npos) {
    const size_t slash = upper.rfind('/', pcapk);
    const size_t start = slash == std::string::npos ? 0 : slash + 1;
    std::string_view folder = std::string_view(upper).substr(start, pcapk - start);
    const size_t dot = folder.rfind('.');
    if (dot != std::string_view::npos && dot + 1 < folder.size()) {
      return std::string(folder.substr(dot + 1));
    }
    return std::string(folder);
  }
  return {};
}

std::string PackNameOrFallback(std::string_view entry_path) {
  std::string pack = PackNameFromEntry(entry_path);
  return pack.empty() ? std::string("MEGACITY") : pack;
}

bool IsModelOverrideFile(std::string_view entry_path) {
  return EndsWithInsensitive(entry_path, ".mesh") || EndsWithInsensitive(entry_path, ".mat");
}

bool ShouldSkipModelTexture(std::string_view pack_name,
                            const std::unordered_set<std::string>& model_override_packs,
                            bool has_model_overrides) {
  if (!has_model_overrides) {
    return false;
  }
  if (model_override_packs.empty()) {
    // No pack folder could be parsed from the mesh/material paths: conservatively treat the
    // whole mod as model-dependent.
    return true;
  }
  return model_override_packs.count(std::string(pack_name)) > 0;
}

// ---------------------------------------------------------------------------
// Minimal ZIP archive reader (STORE + DEFLATE via zlib)
// ---------------------------------------------------------------------------
struct ZipEntry {
  std::string name;
  uint16_t method = 0;
  uint32_t comp_size = 0;
  uint32_t uncomp_size = 0;
  uint32_t local_header_offset = 0;
};

class ZipArchive {
 public:
  bool Open(const std::filesystem::path& path) {
    Close();
    file_ = std::fopen(path.c_str(), "rb");
    if (!file_) {
      return false;
    }
    std::fseek(file_, 0, SEEK_END);
    const long fsize = std::ftell(file_);
    if (fsize < 22) {
      Close();
      return false;
    }
    const size_t tail_len = static_cast<size_t>(std::min<long>(fsize, 65557L));
    std::vector<uint8_t> tail(tail_len);
    std::fseek(file_, fsize - static_cast<long>(tail_len), SEEK_SET);
    if (std::fread(tail.data(), 1, tail_len, file_) != tail_len) {
      Close();
      return false;
    }
    size_t eocd = std::string::npos;
    for (size_t i = tail_len - 22 + 1; i-- > 0;) {
      if (tail[i] == 0x50 && tail[i + 1] == 0x4B && tail[i + 2] == 0x05 && tail[i + 3] == 0x06) {
        eocd = i;
        break;
      }
    }
    if (eocd == std::string::npos) {
      Close();
      return false;
    }
    const uint16_t total_entries = Le16(tail.data() + eocd + 10);
    const uint32_t cd_size = Le32(tail.data() + eocd + 12);
    const uint32_t cd_offset = Le32(tail.data() + eocd + 16);
    if (static_cast<uint64_t>(cd_offset) + cd_size > static_cast<uint64_t>(fsize)) {
      Close();
      return false;
    }
    std::vector<uint8_t> cd(cd_size);
    std::fseek(file_, static_cast<long>(cd_offset), SEEK_SET);
    if (std::fread(cd.data(), 1, cd_size, file_) != cd_size) {
      Close();
      return false;
    }
    size_t pos = 0;
    entries_.reserve(total_entries);
    for (uint16_t i = 0; i < total_entries; ++i) {
      if (pos + 46 > cd.size() || Le32(cd.data() + pos) != 0x02014B50u) {
        break;
      }
      ZipEntry e;
      e.method = Le16(cd.data() + pos + 10);
      e.comp_size = Le32(cd.data() + pos + 20);
      e.uncomp_size = Le32(cd.data() + pos + 24);
      const uint16_t name_len = Le16(cd.data() + pos + 28);
      const uint16_t extra_len = Le16(cd.data() + pos + 30);
      const uint16_t comment_len = Le16(cd.data() + pos + 32);
      e.local_header_offset = Le32(cd.data() + pos + 42);
      if (pos + 46 + name_len > cd.size()) {
        break;
      }
      e.name.assign(reinterpret_cast<const char*>(cd.data() + pos + 46), name_len);
      // Normalize Windows separators if present.
      std::replace(e.name.begin(), e.name.end(), '\\', '/');
      entries_.push_back(std::move(e));
      pos += 46 + name_len + extra_len + comment_len;
    }
    return !entries_.empty();
  }

  void Close() {
    if (file_) {
      std::fclose(file_);
      file_ = nullptr;
    }
    entries_.clear();
  }

  ~ZipArchive() { Close(); }

  const std::vector<ZipEntry>& Entries() const noexcept { return entries_; }

  bool Extract(const ZipEntry& e, std::vector<uint8_t>& out) const {
    if (!file_ || e.uncomp_size > (256u << 20)) {
      return false;
    }
    uint8_t lhdr[30] = {};
    if (std::fseek(file_, static_cast<long>(e.local_header_offset), SEEK_SET) != 0 ||
        std::fread(lhdr, 1, sizeof(lhdr), file_) != sizeof(lhdr) ||
        Le32(lhdr) != 0x04034B50u) {
      return false;
    }
    const uint16_t name_len = Le16(lhdr + 26);
    const uint16_t extra_len = Le16(lhdr + 28);
    const long data_off = static_cast<long>(e.local_header_offset) + 30 + name_len + extra_len;
    if (std::fseek(file_, data_off, SEEK_SET) != 0) {
      return false;
    }
    if (e.method == 0) {  // STORE
      out.resize(e.uncomp_size);
      return e.uncomp_size == 0 || std::fread(out.data(), 1, e.uncomp_size, file_) == e.uncomp_size;
    }
    if (e.method == 8) {  // DEFLATE
      std::vector<uint8_t> comp(e.comp_size);
      if (e.comp_size > 0 && std::fread(comp.data(), 1, e.comp_size, file_) != e.comp_size) {
        return false;
      }
      out.resize(e.uncomp_size);
      z_stream zs{};
      if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
        return false;
      }
      zs.next_in = comp.data();
      zs.avail_in = static_cast<uInt>(comp.size());
      zs.next_out = out.data();
      zs.avail_out = static_cast<uInt>(out.size());
      const int ret = inflate(&zs, Z_FINISH);
      inflateEnd(&zs);
      return ret == Z_STREAM_END && zs.total_out == e.uncomp_size;
    }
    return false;
  }

 private:
  std::FILE* file_ = nullptr;
  std::vector<ZipEntry> entries_;
};

// ---------------------------------------------------------------------------
// Xbox 360 pack texture fingerprint index (cached on disk per XEPACK)
// ---------------------------------------------------------------------------
struct X360TexFingerprint {
  uint64_t base_hash = 0;
  uint32_t base_size = 0;
  uint64_t full_hash = 0;
  uint32_t full_size = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t format = 0;
};

uint32_t XenosBaseSizeBytes(uint32_t width, uint32_t height, uint32_t pitch_units, uint32_t fmt,
                            bool tiled) noexcept {
  // Xenos DXT formats: 18 = DXT1 (8 bytes/block), 19 = DXT2/3 (16), 20 = DXT4/5 (16), 54 = DXN (16)
  // Uncompressed 32bpp: 6 = 8_8_8_8 (4 bytes/pixel)
  uint32_t bpb = 16;
  uint32_t block_dim = 4;
  switch (fmt) {
    case 18:  // k_DXT1
    case 52:  // k_DXT1_AS_16_16_16_16
      bpb = 8;
      break;
    case 19:  // k_DXT2_3
    case 20:  // k_DXT4_5
    case 49:  // k_DXT3A
    case 50:  // k_DXT5A
    case 54:  // k_DXN
      bpb = (fmt == 49 || fmt == 50) ? 8 : 16;
      break;
    case 6:  // k_8_8_8_8
      bpb = 4;
      block_dim = 1;
      break;
    default:
      return 0;
  }
  const uint32_t bw = (width + block_dim - 1) / block_dim;
  const uint32_t bh = (height + block_dim - 1) / block_dim;
  const uint32_t pitch_texels = pitch_units * 32u;
  const uint32_t pitch_blocks = std::max(bw, (pitch_texels + block_dim - 1) / block_dim);
  const uint32_t aligned_pitch_blocks =
      tiled ? ((pitch_blocks + 31u) & ~31u) : pitch_blocks;
  const uint32_t aligned_bh = tiled ? ((bh + 31u) & ~31u) : bh;
  return aligned_pitch_blocks * aligned_bh * bpb;
}

std::filesystem::path FindPackFile(const std::filesystem::path& game_root,
                                   const std::string& pack_name) {
  if (game_root.empty() || pack_name.empty()) {
    return {};
  }
  std::error_code ec;
  const std::array<std::filesystem::path, 2> dirs = {
      game_root / "packs",
      game_root / "game" / "packs",
  };
  const std::string want = ToUpper(pack_name) + ".XEPACK";
  for (const auto& dir : dirs) {
    if (!std::filesystem::is_directory(dir, ec)) {
      continue;
    }
    const auto exact = dir / want;
    if (std::filesystem::is_regular_file(exact, ec)) {
      return exact;
    }
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
      if (entry.is_regular_file(ec) &&
          ToUpper(entry.path().filename().string()) == want) {
        return entry.path();
      }
    }
  }
  return {};
}

// Loads or builds a tiny text cache mapping lowercase texture name -> X360TexFingerprint.
const std::unordered_map<std::string, X360TexFingerprint>& LoadPackIndex(
    const std::string& pack_name, const std::filesystem::path& game_root,
    const std::filesystem::path& cache_root,
    std::unordered_map<std::string, std::unordered_map<std::string, X360TexFingerprint>>& mem,
    bool has_real_hash) {
  const std::string key = ToUpper(pack_name);
  if (auto it = mem.find(key); it != mem.end()) {
    return it->second;
  }
  auto& table = mem[key];
  if (!has_real_hash) {
    // Wait until SetHashFunction registers the renderer's real XXH3-64 before indexing or
    // writing cache files, so fallback FNV-1a hashes never pollute disk.
    mem.erase(key);
    static const std::unordered_map<std::string, X360TexFingerprint> kEmpty;
    return kEmpty;
  }
  const std::filesystem::path pack_path = FindPackFile(game_root, key);
  if (pack_path.empty()) {
    return table;
  }
  std::error_code ec;
  const uint64_t pack_size = static_cast<uint64_t>(std::filesystem::file_size(pack_path, ec));
  const auto pack_mtime = std::filesystem::last_write_time(pack_path, ec);
  const uint64_t pack_time = ec ? 0 : static_cast<uint64_t>(pack_mtime.time_since_epoch().count());

  std::filesystem::path cache_file;
  if (!cache_root.empty()) {
    const std::filesystem::path dir = cache_root / "texmod_index_v2";
    std::filesystem::create_directories(dir, ec);
    cache_file = dir / (key + ".idx");
    std::ifstream in(cache_file);
    if (in) {
      std::string header;
      uint64_t c_sz = 0, c_tm = 0;
      if (in >> header >> c_sz >> c_tm && header == "WOSMODIDX2" && c_sz == pack_size &&
          c_tm == pack_time) {
        std::string nm;
        X360TexFingerprint fp;
        while (in >> nm >> std::hex >> fp.base_hash >> fp.full_hash >> std::dec >> fp.base_size >>
               fp.full_size >> fp.width >> fp.height >> fp.format) {
          table[nm] = fp;
        }
        return table;
      }
    }
  }

  std::vector<uint8_t> stream;
  std::string err;
  if (!wos::pack::DecompressXepackFile(pack_path.string(), stream, &err)) {
    return table;
  }
  std::vector<wos::pack::RawTextureEntry> entries;
  if (!wos::pack::ScanXepackTextures(stream, entries)) {
    return table;
  }
  for (const auto& e : entries) {
    if (!e.data || e.data_size == 0) {
      continue;
    }
    X360TexFingerprint fp;
    fp.full_size = static_cast<uint32_t>(e.data_size);
    fp.full_hash = HashBytesXXH3(e.data, e.data_size);
    const uint32_t est_base =
        XenosBaseSizeBytes(e.width, e.height, e.pitch, e.format, e.tiled);
    fp.base_size = (est_base > 0 && est_base <= fp.full_size) ? est_base : fp.full_size;
    fp.base_hash = (fp.base_size == fp.full_size) ? fp.full_hash
                                                  : HashBytesXXH3(e.data, fp.base_size);
    fp.width = e.width;
    fp.height = e.height;
    fp.format = e.format;
    table[ToLower(e.name)] = fp;
  }
  if (!cache_file.empty()) {
    std::ofstream out(cache_file, std::ios::trunc);
    if (out) {
      out << "WOSMODIDX2 " << pack_size << " " << pack_time << "\n";
      for (const auto& [nm, fp] : table) {
        out << nm << " " << std::hex << fp.base_hash << " " << fp.full_hash << std::dec << " "
            << fp.base_size << " " << fp.full_size << " " << fp.width << " " << fp.height << " "
            << fp.format << "\n";
      }
    }
  }
  return table;
}

// ---------------------------------------------------------------------------
// Global mod manager state
// ---------------------------------------------------------------------------
struct State {
  std::mutex lock;
  bool initialized = false;
  std::filesystem::path mods_root;
  std::filesystem::path game_root;
  std::filesystem::path cache_root;
  std::filesystem::path legacy_tex_dir;

  std::unordered_map<std::string, bool> enabled_overrides;
  std::vector<ModEntry> mods;

  // Active converted PC model overrides.
  std::vector<std::shared_ptr<const PcModelReplacement>> active_models;

  // Active PC replacement tables (keyed by X360 XXH3-64 hash).
  std::unordered_map<uint64_t, std::shared_ptr<const PcTextureReplacement>> pc_by_base_hash;
  std::unordered_map<uint64_t, std::shared_ptr<const PcTextureReplacement>> pc_by_full_hash;
  std::unordered_set<uint32_t> pc_base_sizes;
  std::unordered_set<uint32_t> pc_full_sizes;

  // Active raw X360 <xxh3>.bin replacements.
  std::unordered_map<uint64_t, std::pair<std::filesystem::path, uint32_t>> raw_paths;
  std::unordered_map<uint64_t, std::shared_ptr<const std::vector<uint8_t>>> raw_loaded;
  std::unordered_set<uint32_t> raw_sizes;

  // Lock-free copy of candidate sizes for zero-overhead fast rejection in UploadFromGuest().
  std::atomic<bool> has_any_mods{false};
  std::atomic<uint64_t> generation{1};

  // Cached XEPACK texture fingerprint tables.
  std::unordered_map<std::string, std::unordered_map<std::string, X360TexFingerprint>> pack_cache;

  // Pluggable XXH3-64 implementation supplied by the renderer (avoids duplicating xxhash).
  std::atomic<HashFn> hash_fn{nullptr};
};

State& GetState() {
  static State s;
  return s;
}

std::filesystem::path StateFilePath(const std::filesystem::path& mods_root) {
  return mods_root / "mods_state.txt";
}

void LoadStateFile(State& s) {
  s.enabled_overrides.clear();
  if (s.mods_root.empty()) {
    return;
  }
  std::ifstream in(StateFilePath(s.mods_root));
  if (!in) {
    return;
  }
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    const size_t eq = line.rfind('=');
    if (eq == std::string::npos || eq == 0 || eq + 1 >= line.size()) {
      continue;
    }
    const std::string id = line.substr(0, eq);
    const std::string val = line.substr(eq + 1);
    s.enabled_overrides[id] = (val == "1" || ToLower(val) == "true" || ToLower(val) == "on");
  }
}

void SaveStateFile(const State& s) {
  if (s.mods_root.empty()) {
    return;
  }
  std::error_code ec;
  std::filesystem::create_directories(s.mods_root, ec);
  std::ofstream out(StateFilePath(s.mods_root), std::ios::trunc);
  if (!out) {
    return;
  }
  for (const auto& [id, en] : s.enabled_overrides) {
    out << id << "=" << (en ? "1" : "0") << "\n";
  }
}

void RegisterRawBinFile(State& s, const std::filesystem::path& file_path, uint32_t& count_out) {
  const std::string fn = file_path.filename().string();
  unsigned long long hash = 0;
  char tail[8] = {};
  if (std::sscanf(fn.c_str(), "%16llx%7s", &hash, tail) != 2 || std::string(tail) != ".bin") {
    return;
  }
  std::error_code ec;
  const auto sz = std::filesystem::file_size(file_path, ec);
  if (ec || sz == 0 || sz > (256u << 20)) {
    return;
  }
  s.raw_paths[hash] = {file_path, static_cast<uint32_t>(sz)};
  s.raw_sizes.insert(static_cast<uint32_t>(sz));
  ++count_out;
}

void IndexPcTexture(State& s, const std::string& entry_name, const std::vector<uint8_t>& file_bytes,
                    const std::string& mod_id, bool load_pixels, bool skip_model_texture,
                    std::unordered_set<std::string>& seen_tex_names, uint32_t& total_tex,
                    uint32_t& matched_tex, uint32_t& skipped_tex) {
  const std::string short_name = ShortTexNameFromEntry(entry_name);
  if (short_name.empty()) {
    return;
  }
  const std::string pack_name = PackNameOrFallback(entry_name);
  if (skip_model_texture) {
    const std::string skip_key = "model-skip/" + pack_name + "/" + short_name;
    if (seen_tex_names.insert(skip_key).second) {
      ++total_tex;
      ++skipped_tex;
    }
    return;
  }
  if (seen_tex_names.count(short_name) > 0) {
    return;
  }
  seen_tex_names.insert(short_name);
  ++total_tex;

  const bool has_real_hash = s.hash_fn.load(std::memory_order_acquire) != nullptr;
  const X360TexFingerprint* fp_ptr = nullptr;
  const auto& idx =
      LoadPackIndex(pack_name, s.game_root, s.cache_root, s.pack_cache, has_real_hash);
  if (auto it = idx.find(short_name); it != idx.end()) {
    fp_ptr = &it->second;
  } else if (pack_name != "GAME") {
    const auto& game_idx =
        LoadPackIndex("GAME", s.game_root, s.cache_root, s.pack_cache, has_real_hash);
    if (auto git = game_idx.find(short_name); git != game_idx.end()) {
      fp_ptr = &git->second;
    }
  }
  if (!fp_ptr) {
    return;
  }
  const X360TexFingerprint& fp = *fp_ptr;
  ++matched_tex;

  if (!load_pixels) {
    return;
  }
  auto rep = std::make_shared<PcTextureReplacement>();
  if (!ParsePcWrapTex(file_bytes, entry_name, mod_id, *rep)) {
    return;
  }
  if (rep->name.empty()) {
    rep->name = short_name;
  }
  s.pc_by_base_hash[fp.base_hash] = rep;
  s.pc_base_sizes.insert(fp.base_size);
  s.pc_by_full_hash[fp.full_hash] = rep;
  s.pc_full_sizes.insert(fp.full_size);
}

void RebuildLocked(State& s) {
  s.mods.clear();
  s.active_models.clear();
  s.pc_by_base_hash.clear();
  s.pc_by_full_hash.clear();
  s.pc_base_sizes.clear();
  s.pc_full_sizes.clear();
  s.raw_paths.clear();
  s.raw_loaded.clear();
  s.raw_sizes.clear();

  LoadStateFile(s);

  std::error_code ec;
  if (!s.mods_root.empty() && std::filesystem::is_directory(s.mods_root, ec)) {
    std::vector<std::filesystem::directory_entry> entries;
    for (const auto& entry : std::filesystem::directory_iterator(s.mods_root, ec)) {
      entries.push_back(entry);
    }
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
      return a.path().filename().string() < b.path().filename().string();
    });

    std::vector<std::string> tpf_ids;
    for (const auto& entry : entries) {
      std::error_code tec;
      const std::string tid = entry.path().filename().string();
      if (!tid.empty() && tid[0] != '.' && entry.is_regular_file(tec) &&
          EndsWithInsensitive(tid, ".tpf")) {
        tpf_ids.push_back(tid);
      }
    }
    std::vector<tpf::ModInfo> tpf_infos;
    if (!tpf_ids.empty()) {
      tpf::Rebuild(s.mods_root, tpf_ids, s.enabled_overrides, tpf_infos);
    } else {
      tpf::Clear();
    }
    size_t tpf_idx = 0;

    for (const auto& entry : entries) {
      const std::string id = entry.path().filename().string();
      if (id.empty() || id[0] == '.' || id == "mods_state.txt") {
        continue;
      }

      // Standalone `mods/textures/*.bin` directory.
      if (entry.is_directory(ec) && ToLower(id) == "textures") {
        uint32_t raw_count = 0;
        for (const auto& tex : std::filesystem::directory_iterator(entry.path(), ec)) {
          if (tex.is_regular_file(ec)) {
            RegisterRawBinFile(s, tex.path(), raw_count);
          }
        }
        continue;
      }

      if (entry.is_regular_file(ec) && EndsWithInsensitive(id, ".tpf")) {
        ModEntry mod;
        mod.id = id;
        mod.path = entry.path().string();
        mod.is_archive = true;
        mod.name = entry.path().stem().string();
        mod.type = "TPF";
        const auto ov = s.enabled_overrides.find(id);
        mod.enabled = (ov == s.enabled_overrides.end()) ? true : ov->second;
        if (tpf_idx < tpf_infos.size() && tpf_infos[tpf_idx].id == id) {
          const auto& info = tpf_infos[tpf_idx++];
          mod.texture_count = info.texture_count;
          mod.matched_count = info.matched_count;
          mod.skipped_count = info.skipped_count;
        }
        s.mods.push_back(std::move(mod));
        continue;
      }

      const bool is_wosmod =
          entry.is_regular_file(ec) &&
          (EndsWithInsensitive(id, ".wosmod") || EndsWithInsensitive(id, ".zip"));
      const bool is_dir = entry.is_directory(ec);
      if (!is_wosmod && !is_dir) {
        continue;
      }

      ModEntry mod;
      mod.id = id;
      mod.path = entry.path().string();
      mod.is_archive = is_wosmod;
      mod.name = is_wosmod ? entry.path().stem().string() : id;
      mod.type = is_wosmod ? "Texture" : "Folder";
      const auto ov = s.enabled_overrides.find(id);
      mod.enabled = (ov == s.enabled_overrides.end()) ? true : ov->second;

      std::unordered_set<std::string> seen_tex;
      std::unordered_set<std::string> model_override_packs;
      std::unordered_set<std::string> parsed_model_packs;
      auto record_model_override = [&](std::string_view path) {
        ++mod.model_override_count;
        std::string pack = PackNameFromEntry(path);
        if (!pack.empty()) {
          model_override_packs.insert(std::move(pack));
        }
      };
      std::unordered_set<uint32_t> seen_mesh_hashes;
      auto apply_mesh = [&](std::string_view entry_path, const std::vector<uint8_t>& bytes) -> bool {
        if (bytes.size() >= 0x20 && std::memcmp(bytes.data(), "WRAP", 4) == 0 &&
            Le32(bytes.data() + 0x0c) >= 1) {
          const uint32_t c0_sz = Le32(bytes.data() + 0x14);
          const uint64_t c0_off = 0x18ull + Le32(bytes.data() + 0x18);
          if (c0_sz >= 8 && c0_off + 8 <= bytes.size()) {
            const uint32_t mh = Le32(bytes.data() + c0_off + 4);
            if (mh != 0 && seen_mesh_hashes.count(mh) > 0) {
              // Identical mesh hash repeated across mission PCAPKs (e.g. rvbigc000 x31).
              std::string pack = PackNameFromEntry(entry_path);
              if (!pack.empty()) parsed_model_packs.insert(std::move(pack));
              return true;
            }
          }
        }
        auto model = std::make_shared<PcModelReplacement>();
        if (!ParsePcWrapMesh(bytes, std::string(entry_path), mod.id, *model))
          return false;
        if (model->mesh_hash != 0) seen_mesh_hashes.insert(model->mesh_hash);
        std::string pack = PackNameFromEntry(entry_path);
        if (!pack.empty()) {
          model->pack_name = pack;
          parsed_model_packs.insert(std::move(pack));
        }
        if (mod.enabled) {
          ++mod.model_applied_count;
          s.active_models.push_back(std::move(model));
        }
        return true;
      };
      if (is_wosmod) {
        ZipArchive zip;
        if (zip.Open(entry.path())) {
          // 1. Read optional mod.wosmeta and detect .mesh/.mat overrides before indexing any .tex.
          for (const auto& ze : zip.Entries()) {
            if (EndsWithInsensitive(ze.name, "mod.wosmeta")) {
              std::vector<uint8_t> meta_bytes;
              if (zip.Extract(ze, meta_bytes)) {
                const std::string_view json(reinterpret_cast<const char*>(meta_bytes.data()),
                                            meta_bytes.size());
                if (const auto v = JsonStringField(json, "name"); !v.empty()) mod.name = v;
                if (const auto v = JsonStringField(json, "author"); !v.empty()) mod.author = v;
                if (const auto v = JsonStringField(json, "version"); !v.empty()) mod.version = v;
                if (const auto v = JsonStringField(json, "description"); !v.empty())
                  mod.description = v;
                if (const auto v = JsonStringField(json, "type"); !v.empty()) mod.type = v;
              }
            } else if (IsModelOverrideFile(ze.name)) {
              record_model_override(ze.name);
              if (EndsWithInsensitive(ze.name, ".mesh")) {
                std::vector<uint8_t> mesh_bytes;
                if (zip.Extract(ze, mesh_bytes)) apply_mesh(ze.name, mesh_bytes);
              }
            }
          }
          // 2. Index .tex replacements. Textures in a pack whose model parsed are applied to the
          //    substituted mesh; if no valid model exists for that pack they stay skipped.
          for (const auto& ze : zip.Entries()) {
            if (!EndsWithInsensitive(ze.name, ".tex")) {
              continue;
            }
            const std::string pack = PackNameOrFallback(ze.name);
            const bool skip_model =
                ShouldSkipModelTexture(pack, model_override_packs, mod.model_override_count > 0) &&
                parsed_model_packs.count(pack) == 0;
            std::vector<uint8_t> bytes;
            if (mod.enabled && !skip_model) {
              if (!zip.Extract(ze, bytes)) {
                continue;
              }
            }
            IndexPcTexture(s, ze.name, bytes, mod.id, mod.enabled && !skip_model, skip_model,
                           seen_tex, mod.texture_count, mod.matched_count, mod.skipped_count);
          }
        }
      } else {
        // Extracted mod folder: scan metadata and model overrides first, then index textures.
        for (const auto& fe : std::filesystem::recursive_directory_iterator(entry.path(), ec)) {
          if (!fe.is_regular_file(ec)) {
            continue;
          }
          const std::string rel = fe.path().string();
          if (EndsWithInsensitive(rel, "mod.wosmeta")) {
            std::vector<uint8_t> meta_bytes;
            if (ReadWholeFile(fe.path(), meta_bytes)) {
              const std::string_view json(reinterpret_cast<const char*>(meta_bytes.data()),
                                          meta_bytes.size());
              if (const auto v = JsonStringField(json, "name"); !v.empty()) mod.name = v;
              if (const auto v = JsonStringField(json, "author"); !v.empty()) mod.author = v;
              if (const auto v = JsonStringField(json, "version"); !v.empty()) mod.version = v;
              if (const auto v = JsonStringField(json, "description"); !v.empty())
                mod.description = v;
              if (const auto v = JsonStringField(json, "type"); !v.empty()) mod.type = v;
            }
          } else if (IsModelOverrideFile(rel)) {
            record_model_override(rel);
            if (EndsWithInsensitive(rel, ".mesh")) {
              std::vector<uint8_t> mesh_bytes;
              if (ReadWholeFile(fe.path(), mesh_bytes)) apply_mesh(rel, mesh_bytes);
            }
          }
        }
        for (const auto& fe : std::filesystem::recursive_directory_iterator(entry.path(), ec)) {
          if (!fe.is_regular_file(ec)) {
            continue;
          }
          const std::string rel = fe.path().string();
          if (EndsWithInsensitive(rel, ".tex")) {
            const std::string pack = PackNameOrFallback(rel);
            const bool skip_model =
                ShouldSkipModelTexture(pack, model_override_packs, mod.model_override_count > 0) &&
                parsed_model_packs.count(pack) == 0;
            std::vector<uint8_t> bytes;
            if (mod.enabled && !skip_model && !ReadWholeFile(fe.path(), bytes)) {
              continue;
            }
            IndexPcTexture(s, rel, bytes, mod.id, mod.enabled && !skip_model, skip_model, seen_tex,
                           mod.texture_count, mod.matched_count, mod.skipped_count);
          } else if (EndsWithInsensitive(rel, ".bin") && mod.enabled) {
            uint32_t raw_cnt = 0;
            RegisterRawBinFile(s, fe.path(), raw_cnt);
            mod.texture_count += raw_cnt;
            mod.matched_count += raw_cnt;
          }
        }
      }
      s.mods.push_back(std::move(mod));
    }
  } else {
    tpf::Clear();
  }

  // Backward-compatible legacy `<state_root>/mods/textures/*.bin`.
  if (!s.legacy_tex_dir.empty() && s.legacy_tex_dir != (s.mods_root / "textures") &&
      std::filesystem::is_directory(s.legacy_tex_dir, ec)) {
    uint32_t raw_count = 0;
    for (const auto& tex : std::filesystem::directory_iterator(s.legacy_tex_dir, ec)) {
      if (tex.is_regular_file(ec)) {
        RegisterRawBinFile(s, tex.path(), raw_count);
      }
    }
  }

  const bool any = !s.pc_by_base_hash.empty() || !s.pc_by_full_hash.empty() ||
                   !s.raw_paths.empty() || !s.active_models.empty() ||
                   tpf::HasActiveOverrides();
  s.has_any_mods.store(any, std::memory_order_release);
  s.generation.fetch_add(1, std::memory_order_acq_rel);
}

}  // namespace

void SetHashFunction(HashFn fn) noexcept {
  State& s = GetState();
  const HashFn prev = s.hash_fn.exchange(fn, std::memory_order_acq_rel);
  if (prev != fn && fn != nullptr) {
    std::lock_guard lock(s.lock);
    s.pack_cache.clear();
    if (s.initialized) {
      RebuildLocked(s);
    }
  }
}

uint64_t HashBytesXXH3(const uint8_t* data, size_t size) noexcept {
  if (!data || size == 0) {
    return 0;
  }
  if (const HashFn fn = GetState().hash_fn.load(std::memory_order_acquire)) {
    return fn(data, size);
  }
  // Fallback FNV-1a (only used if a standalone caller did not register XXH3-64).
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < size; ++i) {
    h ^= data[i];
    h *= 0x100000001b3ull;
  }
  return h;
}

uint32_t LinearMipSizeBytes(uint32_t width, uint32_t height, uint32_t bpb) noexcept {
  const uint32_t bw = std::max(1u, (width + 3u) / 4u);
  const uint32_t bh = std::max(1u, (height + 3u) / 4u);
  return bw * bh * bpb;
}

uint64_t LinearMipChainSizeBytes(uint32_t width, uint32_t height, uint32_t mip_count,
                                 uint32_t bpb) noexcept {
  uint64_t total = 0;
  uint32_t w = width;
  uint32_t h = height;
  for (uint32_t i = 0; i < mip_count; ++i) {
    total += LinearMipSizeBytes(w, h, bpb);
    w = std::max(1u, w >> 1);
    h = std::max(1u, h >> 1);
  }
  return total;
}

bool ParsePcWrapTex(const std::vector<uint8_t>& file_bytes, const std::string& entry_name,
                    const std::string& mod_id, PcTextureReplacement& out) {
  out = PcTextureReplacement{};
  if (file_bytes.size() < 0xAC || std::memcmp(file_bytes.data(), "WRAP", 4) != 0) {
    return false;
  }
  // Standard PC .wrap.wrap.tex layout:
  //   0x6C: resource name hash (u32 LE)
  //   0x78: width (u32 LE), 0x7C: height (u32 LE), 0x80: depth, 0x84: mip_count
  //   0x88: fourcc ("DXT1" / "DXT3" / "DXT5")
  //   0xA4: "PHYS" marker, followed immediately by raw linear DXT pixel payload.
  size_t phys_off = 0xA4;
  if (std::memcmp(file_bytes.data() + phys_off, "PHYS", 4) != 0) {
    // Fallback scan inside first 512 bytes for format variations.
    const size_t limit = std::min<size_t>(file_bytes.size() - 4, 512);
    phys_off = 0;
    for (size_t i = 0x8C; i <= limit; ++i) {
      if (std::memcmp(file_bytes.data() + i, "PHYS", 4) == 0) {
        phys_off = i;
        break;
      }
    }
    if (phys_off == 0) {
      return false;
    }
  }
  const uint32_t name_hash = Le32(file_bytes.data() + 0x6C);
  const uint32_t width = Le32(file_bytes.data() + 0x78);
  const uint32_t height = Le32(file_bytes.data() + 0x7C);
  const uint32_t mips = std::max(1u, Le32(file_bytes.data() + 0x84));
  const char* cc = reinterpret_cast<const char*>(file_bytes.data() + 0x88);
  PcTexFormat fmt = PcTexFormat::kUnknown;
  if (std::memcmp(cc, "DXT1", 4) == 0) {
    fmt = PcTexFormat::kDxt1;
  } else if (std::memcmp(cc, "DXT3", 4) == 0) {
    fmt = PcTexFormat::kDxt3;
  } else if (std::memcmp(cc, "DXT5", 4) == 0) {
    fmt = PcTexFormat::kDxt5;
  } else {
    return false;
  }
  if (width == 0 || height == 0 || width > 8192 || height > 8192 || mips > 14) {
    return false;
  }
  const uint32_t bpb = (fmt == PcTexFormat::kDxt1) ? 8u : 16u;
  const uint64_t expected_base = LinearMipSizeBytes(width, height, bpb);
  const size_t payload_off = phys_off + 4;
  if (payload_off + expected_base > file_bytes.size()) {
    return false;
  }
  const size_t avail = file_bytes.size() - payload_off;
  // Clamp mip_count to what actually fits in the payload.
  uint32_t usable_mips = 0;
  uint64_t used = 0;
  uint32_t mw = width, mh = height;
  for (uint32_t i = 0; i < mips; ++i) {
    const uint32_t msz = LinearMipSizeBytes(mw, mh, bpb);
    if (used + msz > avail) {
      break;
    }
    used += msz;
    ++usable_mips;
    mw = std::max(1u, mw >> 1);
    mh = std::max(1u, mh >> 1);
  }
  if (usable_mips == 0) {
    return false;
  }
  out.width = width;
  out.height = height;
  out.mip_count = usable_mips;
  out.format = fmt;
  out.name_hash = name_hash;
  out.name = ShortTexNameFromEntry(entry_name);
  out.mod_id = mod_id;
  out.pixels.assign(file_bytes.begin() + static_cast<std::ptrdiff_t>(payload_off),
                    file_bytes.begin() + static_cast<std::ptrdiff_t>(payload_off + used));
  return true;
}


namespace {

inline uint16_t Be16(const uint8_t* p) noexcept {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}
inline void PutBe16(uint8_t* p, uint16_t v) noexcept {
  p[0] = static_cast<uint8_t>(v >> 8);
  p[1] = static_cast<uint8_t>(v);
}
inline void PutBe32(uint8_t* p, uint32_t v) noexcept {
  p[0] = static_cast<uint8_t>(v >> 24);
  p[1] = static_cast<uint8_t>(v >> 16);
  p[2] = static_cast<uint8_t>(v >> 8);
  p[3] = static_cast<uint8_t>(v);
}
inline uint16_t HalfBits(float f) noexcept {
  // IEEE binary32 -> binary16 (round-to-nearest, sufficient for authored PC mesh attributes).
  uint32_t x = 0;
  std::memcpy(&x, &f, 4);
  const uint32_t sign = (x >> 16) & 0x8000u;
  int32_t exp = static_cast<int32_t>((x >> 23) & 0xFFu) - 127 + 15;
  uint32_t mant = x & 0x7FFFFFu;
  if (exp <= 0) {
    if (exp < -10) return static_cast<uint16_t>(sign);
    mant = (mant | 0x800000u) >> (1 - exp);
    return static_cast<uint16_t>(sign | ((mant + 0x1000u) >> 13));
  }
  if (exp >= 31) return static_cast<uint16_t>(sign | 0x7C00u);
  mant += 0x1000u;
  if (mant & 0x800000u) {
    mant = 0;
    ++exp;
  }
  return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | ((mant >> 13) & 0x3FFu));
}
inline float HalfToFloat(uint16_t h) noexcept {
  const uint32_t sign = (h & 0x8000u) << 16;
  uint32_t exp = (h >> 10) & 0x1Fu;
  uint32_t mant = h & 0x3FFu;
  uint32_t out = 0;
  if (exp == 0) {
    if (mant == 0) {
      out = sign;
    } else {
      exp = 127 - 14;
      while (!(mant & 0x400u)) {
        mant <<= 1;
        --exp;
      }
      mant &= 0x3FFu;
      out = sign | (exp << 23) | (mant << 13);
    }
  } else if (exp == 31) {
    out = sign | 0x7F800000u | (mant << 13);
  } else {
    out = sign | ((exp + 127 - 15) << 23) | (mant << 13);
  }
  float f = 0;
  std::memcpy(&f, &out, 4);
  return f;
}
inline uint32_t PackDec3(float x, float y, float z) noexcept {
  if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) {
    x = 0.0f;
    y = 1.0f;
    z = 0.0f;
  } else {
    const float len2 = x * x + y * y + z * z;
    if (len2 > 1.0004f) {
      const float inv = 1.0f / std::sqrt(len2);
      x *= inv;
      y *= inv;
      z *= inv;
    }
  }
  auto enc = [](float v) -> uint32_t {
    int32_t q = static_cast<int32_t>(std::lround(std::clamp(v, -1.0f, 1.0f) * 511.0f));
    if (q < -512) q = -512;
    if (q > 511) q = 511;
    return static_cast<uint32_t>(q) & 0x3FFu;
  };
  return enc(x) | (enc(y) << 10) | (enc(z) << 20);
}
std::string MeshShortName(std::string_view entry_path) {
  std::string base = BasenameOf(entry_path);
  std::string out;
  out.reserve(base.size());
  for (char c : base) out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  if (out.size() > 5 && out.compare(out.size() - 5, 5, ".mesh") == 0)
    out.resize(out.size() - 5);
  return out;
}

struct PcSchemaField {
  uint16_t offset = 0, type = 0, usage = 0;
};
struct PcMeshInfo {
  uint32_t mat_hash = 0;
  uint32_t v_off = 0, v_count = 0, i_off = 0, i_count = 0;
  std::array<PcSchemaField, 8> fields{};
};

bool ValidPcSchemaAt(const uint8_t* r, PcMeshInfo& out, size_t* out_stride) {
  // Real PC schema record (verified in 0x8C78CAA6.ch_spiderman_rvb000.wrap.mesh):
  //   {u16 offset, u16 type, u16 usage, u8 usage_index, u8 terminator(0xFF on last)}, 8 records.
  bool seen[8] = {};
  size_t stride = 0;
  static const uint16_t kUsages[8] = {0, 1, 2, 3, 5, 6, 7, 10};
  for (int i = 0; i < 8; ++i) {
    const uint8_t* q = r + i * 8;
    PcSchemaField fld{Le16(q + 0), Le16(q + 2), Le16(q + 4)};
    bool ok_usage = false;
    for (int k = 0; k < 8; ++k)
      if (fld.usage == kUsages[k]) { seen[k] = true; ok_usage = true; break; }
    if (!ok_usage) return false;
    uint32_t sz = 0;
    switch (fld.type) {
      case 4: case 5: case 8: case 15: sz = 4; break;
      case 10: case 16: sz = 8; break;
      default: return false;
    }
    if (fld.offset >= 48) return false;
    stride = std::max(stride, static_cast<size_t>(fld.offset) + sz);
    out.fields[i] = fld;
  }
  for (bool b : seen) if (!b) return false;
  if (stride != 48) return false;
  if (out_stride) *out_stride = stride;
  return true;
}

bool ParsePcMeshInfo(const std::vector<uint8_t>& f, size_t comp0_off, size_t comp0_size,
                     uint32_t mat_hash, uint32_t info_rel, PcMeshInfo& out) {
  if (info_rel + 0x48 > comp0_size) return false;
  const uint8_t* b = f.data() + comp0_off + info_rel;
  out.mat_hash = mat_hash;
  out.v_off = Le32(b + 0x2c);
  out.v_count = Le32(b + 0x34);
  out.i_off = Le32(b + 0x3c);
  out.i_count = Le32(b + 0x44);
  if (out.v_count == 0 || out.i_count == 0 || (out.i_count % 3) != 0) return false;
  if (out.v_count > 200000u || out.i_count > 1000000u) return false;
  return true;
}

const PcSchemaField* FindField(const PcMeshInfo& m, uint16_t usage, uint16_t type,
                               uint16_t* out_off = nullptr) {
  for (const auto& f : m.fields) {
    if (f.type == type && (usage == 0xFFFF || f.usage == usage)) {
      if (out_off) *out_off = f.offset;
      return &f;
    }
  }
  return nullptr;
}

// Canonical merged X360 suit bone palettes (verified from MEGACITY.XEPACK rvb000 @ 0xeb7780):
//   - sub0 (tex1): 0..47 = stock X360 sub0[48], 48..54 = 7 extra bones from sub2
//     ([32, 35, 61, 62, 65, 70, 75] — filled in draw.cpp from sub2's VS float constants).
//   - sub2 (tex2): 0..24 = stock X360 sub2[25], 25..26 = 2 extra bones from sub0
//     ([4, 5] — neck & head, filled in draw.cpp from sub0's VS float constants).
constexpr uint16_t kX360Sub0Ext[55] = {
    0,  1,  2,  3,  4,  5,  8,  11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22,
    23, 24, 25, 26, 30, 31, 36, 38, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51,
    52, 53, 54, 55, 56, 60, 66, 72, 73, 78, 32, 35, 61, 62, 65, 70, 75};
constexpr uint16_t kX360Sub2Ext[27] = {
    0,  1,  3,  8,  11, 30, 31, 32, 35, 36, 38, 41, 60, 61,
    62, 65, 66, 70, 71, 72, 73, 75, 76, 77, 78, 4,  5};

// Returns canonical target X360 slot (0 = tex1/sub0, 2 = tex2/sub2) for known suit materials,
// or -1 if unknown.
int CanonicalSuitSlotForMaterial(uint32_t mesh_hash, uint32_t mat_hash) noexcept {
  if (mesh_hash == 0x8c78caa6u) {  // ch_spiderman_rvb000
    if (mat_hash == 0x1bb85418u) return 0;
    if (mat_hash == 0x1bb85419u) return 2;
  } else if (mesh_hash == 0xd18daa59u) {  // ch_spiderman_rvbigc000
    if (mat_hash == 0x03692a2bu) return 0;
    if (mat_hash == 0x03692a2cu) return 2;
  }
  return -1;
}

}  // namespace

bool RemapSuitBoneId(uint32_t mesh_hash, uint32_t mat_hash, uint16_t bone_id,
                     uint8_t& out_slot) noexcept {
  const int slot = CanonicalSuitSlotForMaterial(mesh_hash, mat_hash);
  if (slot < 0) return false;
  const uint16_t* tgt = (slot == 2) ? kX360Sub2Ext : kX360Sub0Ext;
  const size_t tgt_n = (slot == 2) ? (sizeof(kX360Sub2Ext) / sizeof(kX360Sub2Ext[0]))
                                   : (sizeof(kX360Sub0Ext) / sizeof(kX360Sub0Ext[0]));
  for (size_t k = 0; k < tgt_n; ++k) {
    if (tgt[k] == bone_id) {
      out_slot = static_cast<uint8_t>(k);
      return true;
    }
  }
  return false;
}

bool ParsePcWrapMesh(const std::vector<uint8_t>& f, const std::string& entry_name,
                     const std::string& mod_id, PcModelReplacement& out) {
  out = PcModelReplacement{};
  if (f.size() < 0x60 || std::memcmp(f.data(), "WRAP", 4) != 0) return false;
  if (Le32(f.data() + 0x0c) < 2) return false;
  // Component table: entry 0 at 0x14, each {u32 size, u32 rel}; payload = entry+4 + rel.
  auto comp_off = [&](size_t idx, uint32_t& sz) -> uint64_t {
    const size_t e = 0x14 + idx * 8;
    if (e + 8 > f.size()) return 0;
    sz = Le32(f.data() + e);
    const uint32_t rel = Le32(f.data() + e + 4);
    const uint64_t payload = static_cast<uint64_t>(e + 4) + rel;
    if (payload + sz > f.size()) return 0;
    return payload;
  };
  uint32_t c0_sz = 0, c1_sz = 0;
  const uint64_t c0 = comp_off(0, c0_sz);
  const uint64_t c1 = comp_off(1, c1_sz);
  if (!c0 || !c1 || c0_sz < 0x100 || c1_sz < 16) return false;
  if (c0 + 8 > f.size()) return false;
  out.mesh_hash = Le32(f.data() + c0 + 4);
  out.name = MeshShortName(entry_name);
  out.mod_id = mod_id;
  out.pack_name = PackNameFromEntry(entry_name);

  // External material patches: external table count at 0x30, rel at 0x34 -> table at 0x34+rel.
  const uint32_t ext_count = Le32(f.data() + 0x30);
  const uint32_t ext_rel = Le32(f.data() + 0x34);
  const uint64_t ext_off = 0x34ull + ext_rel;
  struct MatPatch { uint32_t target; uint32_t hash; };
  std::vector<MatPatch> mats;
  if (ext_count > 0 && ext_count < 4096 && ext_off + size_t(ext_count) * 16 <= f.size()) {
    for (uint32_t i = 0; i < ext_count; ++i) {
      const uint64_t o = ext_off + i * 16ull;
      const uint8_t* r = f.data() + o;
      if (std::memcmp(r, "MAT\0", 4) != 0) continue;
      const uint32_t hash = Le32(r + 4);
      const uint32_t rel = Le32(r + 12);
      const uint64_t tgt = o + 12 + rel;
      if (tgt < c0 || tgt + 4 > c0 + c0_sz) continue;
      const uint64_t info_rel = tgt - c0 - 0x20;
      if (info_rel >= c0_sz) continue;
      mats.push_back({static_cast<uint32_t>(info_rel), hash});
    }
  }
  if (mats.empty()) return false;
  out.total_submeshes = static_cast<uint32_t>(mats.size());

  // Fallback global schema scan in case a submesh's schema is placed outside the bone-table tail.
  std::vector<PcMeshInfo> fallback_schemas;
  {
    const uint8_t* c0p = f.data() + c0;
    for (size_t off = 0; off + 64 <= c0_sz; ++off) {
      PcMeshInfo tmp;
      size_t stride = 0;
      if (ValidPcSchemaAt(c0p + off, tmp, &stride)) {
        fallback_schemas.push_back(tmp);
        off += 63;
      }
    }
  }
  if (fallback_schemas.empty()) return false;

  // First pass: parse per-submesh metadata, bone table, and vertex declaration right after bones.
  struct SubMeta {
    PcMeshInfo info;
    std::vector<uint16_t> pc_bones;
    uint16_t off_uv = 0, off_tan = 0, off_pos = 0, off_nrm = 0, off_col = 0, off_bw = 0,
             off_bi = 0, off_bin = 0;
    uint32_t v_off = 0, i_off = 0;
  };
  std::vector<SubMeta> subs;
  subs.reserve(mats.size());
  uint64_t raw_sum = 0;
  for (size_t mi = 0; mi < mats.size(); ++mi) {
    const auto& mp = mats[mi];
    SubMeta sm;
    if (!ParsePcMeshInfo(f, static_cast<size_t>(c0), c0_sz, mp.hash, mp.target, sm.info))
      return false;
    if (sm.info.v_count > 65535u) return false;
    raw_sum += static_cast<uint64_t>(sm.info.v_count) * 48u +
               static_cast<uint64_t>(sm.info.i_count) * 2u;

    const size_t info_base = static_cast<size_t>(c0) + mp.target;
    uint32_t nb = 0;
    if (info_base + 0x58 <= static_cast<size_t>(c0) + c0_sz) {
      const uint32_t p_bones = Le32(f.data() + info_base + 0x24);
      const uint32_t cand_nb = Le32(f.data() + info_base + 0x28);
      if ((p_bones == 0x34u || p_bones == 0u) && cand_nb > 0 && cand_nb <= 128 &&
          info_base + 0x58 + static_cast<size_t>(cand_nb) * 2 <= static_cast<size_t>(c0) + c0_sz) {
        nb = cand_nb;
        sm.pc_bones.resize(nb);
        for (uint32_t bi_i = 0; bi_i < nb; ++bi_i) {
          sm.pc_bones[bi_i] = Le16(f.data() + info_base + 0x58 + bi_i * 2);
        }
      }
    }

    // Locate this submesh's own 8-record vertex schema immediately following its bone table.
    bool found_schema = false;
    if (info_base + 0x58 <= static_cast<size_t>(c0) + c0_sz) {
      const size_t start_rel =
          static_cast<size_t>(mp.target) + 0x58 + ((static_cast<size_t>(nb) * 2 + 3) & ~size_t(3));
      const size_t end_rel = std::min<size_t>(c0_sz, start_rel + 0x40);
      for (size_t off = start_rel; off + 64 <= std::min<size_t>(c0_sz, end_rel + 64); ++off) {
        PcMeshInfo tmp;
        size_t stride = 0;
        if (ValidPcSchemaAt(f.data() + c0 + off, tmp, &stride)) {
          sm.info.fields = tmp.fields;
          found_schema = true;
          break;
        }
      }
    }
    if (!found_schema) {
      sm.info.fields = fallback_schemas[std::min(mi, fallback_schemas.size() - 1)].fields;
    }

    if (!FindField(sm.info, 5, 15, &sm.off_uv) || !FindField(sm.info, 6, 16, &sm.off_tan) ||
        !FindField(sm.info, 0, 10, &sm.off_pos) || !FindField(sm.info, 3, 16, &sm.off_nrm) ||
        !FindField(sm.info, 10, 4, &sm.off_col) || !FindField(sm.info, 1, 8, &sm.off_bw) ||
        !FindField(sm.info, 2, 5, &sm.off_bi) || !FindField(sm.info, 7, 16, &sm.off_bin)) {
      return false;
    }
    subs.push_back(std::move(sm));
  }

  if (raw_sum > c1_sz) return false;
  const uint64_t total_pad = static_cast<uint64_t>(c1_sz) - raw_sum;

  // Validate a candidate comp1 (v_off, i_off) layout across all submeshes by checking bounds,
  // indices, blend-weight sanity, bone-index ranges, and finite unit-ish normals.
  auto score_layout = [&](const std::vector<std::pair<uint32_t, uint32_t>>& offs,
                          bool strict_wsum) -> bool {
    for (size_t mi = 0; mi < subs.size(); ++mi) {
      const SubMeta& sm = subs[mi];
      const uint64_t vo = offs[mi].first;
      const uint64_t io = offs[mi].second;
      const uint64_t vb_bytes = static_cast<uint64_t>(sm.info.v_count) * 48u;
      const uint64_t ib_bytes = static_cast<uint64_t>(sm.info.i_count) * 2u;
      if (vo + vb_bytes > c1_sz || io + ib_bytes > c1_sz) return false;
      const uint8_t* vb = f.data() + c1 + vo;
      const uint8_t* ib = f.data() + c1 + io;
      for (uint32_t ii = 0; ii < sm.info.i_count; ++ii) {
        if (Le16(ib + static_cast<size_t>(ii) * 2) >= sm.info.v_count) return false;
      }
      const uint32_t step = std::max(1u, sm.info.v_count / 64u);
      const size_t nb = sm.pc_bones.size();
      for (uint32_t vi = 0; vi < sm.info.v_count; vi += step) {
        const uint8_t* v = vb + static_cast<size_t>(vi) * 48u;
        const uint8_t* bw = v + sm.off_bw;
        const uint8_t* bi = v + sm.off_bi;
        const int wsum = int(bw[0]) + int(bw[1]) + int(bw[2]) + int(bw[3]);
        if (strict_wsum) {
          if (wsum > 0 && (wsum < 245 || wsum > 265)) return false;
        } else {
          if (wsum > 265) return false;
        }
        if (nb > 0) {
          for (int k = 0; k < 4; ++k) {
            if (bw[k] > 0 && bi[k] >= nb) return false;
          }
        }
        const float nx = HalfToFloat(Le16(v + sm.off_nrm));
        const float ny = HalfToFloat(Le16(v + sm.off_nrm + 2));
        const float nz = HalfToFloat(Le16(v + sm.off_nrm + 4));
        const float n2 = nx * nx + ny * ny + nz * nz;
        if (!std::isfinite(n2) || n2 < 0.25f || n2 > 2.25f) return false;
      }
    }
    return true;
  };

  auto build_layout = [&](uint32_t mode, size_t pad_idx,
                          uint32_t pad_bytes) -> std::vector<std::pair<uint32_t, uint32_t>> {
    // mode 0: no pad (or pad at end), mode 1: pad before sub0 verts,
    // mode 2: pad after sub[pad_idx] verts, mode 3: pad after sub[pad_idx] indices
    std::vector<std::pair<uint32_t, uint32_t>> offs(subs.size());
    uint64_t cur = (mode == 1) ? pad_bytes : 0u;
    for (size_t mi = 0; mi < subs.size(); ++mi) {
      offs[mi].first = static_cast<uint32_t>(cur);
      cur += static_cast<uint64_t>(subs[mi].info.v_count) * 48u;
      if (mode == 2 && mi == pad_idx) cur += pad_bytes;
      offs[mi].second = static_cast<uint32_t>(cur);
      cur += static_cast<uint64_t>(subs[mi].info.i_count) * 2u;
      if (mode == 3 && mi == pad_idx) cur += pad_bytes;
    }
    return offs;
  };

  auto try_find_layout = [&](bool strict_wsum,
                             std::vector<std::pair<uint32_t, uint32_t>>& out_offs,
                             uint32_t& out_pad) -> bool {
    // 1. Observed WRAP padding first when total_pad > 0 (verified: pad=2 after sub0 verts on
    //    rvb000 & rvbigc000), checking non-degenerate index uniqueness too.
    if (total_pad > 0 && total_pad <= 16) {
      const uint32_t pad_b = static_cast<uint32_t>(total_pad);
      auto has_nondegen_tris = [&](const std::vector<std::pair<uint32_t, uint32_t>>& offs) -> bool {
        uint32_t good = 0, total = 0;
        for (size_t mi = 0; mi < subs.size(); ++mi) {
          const uint8_t* ib = f.data() + c1 + offs[mi].second;
          const uint32_t n = std::min<uint32_t>(subs[mi].info.i_count, 300u);
          for (uint32_t ii = 0; ii + 2 < n; ii += 3) {
            const uint16_t a = Le16(ib + ii * 2);
            const uint16_t b = Le16(ib + (ii + 1) * 2);
            const uint16_t c = Le16(ib + (ii + 2) * 2);
            ++total;
            if (a != b && b != c && a != c) ++good;
          }
        }
        return total == 0 || good * 2 >= total;
      };
      for (uint32_t mode : {2u, 3u, 1u}) {
        const size_t max_i = (mode == 1u) ? 1u : subs.size();
        for (size_t pi = 0; pi < max_i; ++pi) {
          auto cand = build_layout(mode, pi, pad_b);
          if (score_layout(cand, strict_wsum) && has_nondegen_tris(cand)) {
            out_offs = std::move(cand);
            out_pad = pad_b;
            return true;
          }
        }
      }
    }
    // 2. Exact tightly packed (or trailing pad).
    {
      auto cand = build_layout(0, 0, 0);
      if (score_layout(cand, strict_wsum)) {
        out_offs = std::move(cand);
        out_pad = 0;
        return true;
      }
    }
    // 3. Fallback: 4-byte aligned buffers inside comp1.
    std::vector<std::pair<uint32_t, uint32_t>> cand(subs.size());
    uint64_t cur = 0;
    for (size_t mi = 0; mi < subs.size(); ++mi) {
      cur = (cur + 3u) & ~3ull;
      cand[mi].first = static_cast<uint32_t>(cur);
      cur += static_cast<uint64_t>(subs[mi].info.v_count) * 48u;
      cur = (cur + 3u) & ~3ull;
      cand[mi].second = static_cast<uint32_t>(cur);
      cur += static_cast<uint64_t>(subs[mi].info.i_count) * 2u;
    }
    if (cur <= c1_sz && score_layout(cand, strict_wsum)) {
      out_offs = std::move(cand);
      out_pad = static_cast<uint32_t>(total_pad);
      return true;
    }
    return false;
  };

  std::vector<std::pair<uint32_t, uint32_t>> chosen;
  uint32_t detected_pad = 0;
  // Pass 1 requires strict blend-weight sums (~255) for maximum alignment discrimination;
  // Pass 2 accepts unnormalized weights (which are normalized to 255 during conversion below).
  const bool layout_ok = try_find_layout(true, chosen, detected_pad) ||
                         try_find_layout(false, chosen, detected_pad);
  if (!layout_ok) return false;
  out.detected_pad = detected_pad;

  struct Group {
    uint32_t mat_hash = 0;
    uint32_t target_slot = 0;
    uint32_t base_vertex = 0;
    uint32_t unmapped_bones = 0;
    std::vector<uint16_t> bone_palette;
    std::vector<uint8_t> verts;
    std::vector<uint32_t> indices;
  };
  std::vector<Group> groups;
  uint32_t next_fallback_slot = 0;
  for (size_t mi = 0; mi < subs.size(); ++mi) {
    SubMeta& sm = subs[mi];
    sm.v_off = chosen[mi].first;
    sm.i_off = chosen[mi].second;
    const uint8_t* vb = f.data() + c1 + sm.v_off;
    const uint8_t* ib = f.data() + c1 + sm.i_off;

    Group* g = nullptr;
    for (auto& gr : groups) {
      if (gr.mat_hash == sm.info.mat_hash) {
        g = &gr;
        break;
      }
    }
    if (!g) {
      Group ng;
      ng.mat_hash = sm.info.mat_hash;
      const int canon_slot = CanonicalSuitSlotForMaterial(out.mesh_hash, sm.info.mat_hash);
      if (canon_slot >= 0) {
        ng.target_slot = static_cast<uint32_t>(canon_slot);
        const uint16_t* pal = (canon_slot == 2) ? kX360Sub2Ext : kX360Sub0Ext;
        const size_t pal_n = (canon_slot == 2) ? (sizeof(kX360Sub2Ext) / sizeof(kX360Sub2Ext[0]))
                                               : (sizeof(kX360Sub0Ext) / sizeof(kX360Sub0Ext[0]));
        ng.bone_palette.assign(pal, pal + pal_n);
      } else {
        ng.target_slot = next_fallback_slot;
        next_fallback_slot += 2;
        ng.bone_palette = sm.pc_bones;
      }
      groups.push_back(std::move(ng));
      g = &groups.back();
    }

    auto remap_bone = [&](uint8_t raw_idx) -> uint8_t {
      if (sm.pc_bones.empty()) return raw_idx;
      if (raw_idx >= sm.pc_bones.size()) {
        ++g->unmapped_bones;
        return 0;
      }
      const uint16_t bid = sm.pc_bones[raw_idx];
      if (CanonicalSuitSlotForMaterial(out.mesh_hash, sm.info.mat_hash) >= 0) {
        uint8_t mapped = 0;
        if (RemapSuitBoneId(out.mesh_hash, sm.info.mat_hash, bid, mapped)) return mapped;
        ++g->unmapped_bones;
        return 0;
      }
      return raw_idx;
    };

    g->base_vertex = static_cast<uint32_t>(g->verts.size() / 36);
    const size_t vbase = g->verts.size();
    g->verts.resize(vbase + static_cast<size_t>(sm.info.v_count) * 36);
    for (uint32_t vi = 0; vi < sm.info.v_count; ++vi) {
      const uint8_t* src = vb + static_cast<size_t>(vi) * 48;
      uint8_t* dst = g->verts.data() + vbase + static_cast<size_t>(vi) * 36;
      std::memset(dst, 0, 36);
      // TEXCOORD0: half2 (u,v) -> guest BE half2.
      PutBe16(dst + 0, HalfBits(HalfToFloat(Le16(src + sm.off_uv))));
      PutBe16(dst + 2, HalfBits(HalfToFloat(Le16(src + sm.off_uv + 2))));
      // TANGENT/NORMAL/BINORMAL: half4 xyz -> DEC3N 10:10:10:2 (NaN-safe, normalized).
      auto pack_half_vec = [&](uint16_t off, uint8_t* to) {
        const float x = HalfToFloat(Le16(src + off));
        const float y = HalfToFloat(Le16(src + off + 2));
        const float z = HalfToFloat(Le16(src + off + 4));
        PutBe32(to, PackDec3(x, y, z));
      };
      pack_half_vec(sm.off_tan, dst + 4);
      pack_half_vec(sm.off_nrm, dst + 16);
      pack_half_vec(sm.off_bin, dst + 32);
      // POSITION0: SHORT4N -> four BE i16.
      for (int k = 0; k < 4; ++k)
        PutBe16(dst + 8 + k * 2, Le16(src + sm.off_pos + k * 2));
      // COLOR0: D3DCOLOR (LE u32) stored BE so CopyVertexBytes yields B8G8R8A8 host order.
      PutBe32(dst + 20, Le32(src + sm.off_col));
      // BLENDWEIGHT0 (UBYTE4N): normalize if sum != 255.
      uint8_t bw_n[4] = {src[sm.off_bw + 0], src[sm.off_bw + 1], src[sm.off_bw + 2],
                         src[sm.off_bw + 3]};
      const int wsum = int(bw_n[0]) + int(bw_n[1]) + int(bw_n[2]) + int(bw_n[3]);
      if (wsum > 0 && wsum != 255) {
        int acc = 0;
        int best_k = 0;
        for (int k = 0; k < 4; ++k) {
          bw_n[k] = static_cast<uint8_t>(std::lround(double(bw_n[k]) * 255.0 / double(wsum)));
          acc += bw_n[k];
          if (bw_n[k] > bw_n[best_k]) best_k = k;
        }
        const int diff = 255 - acc;
        bw_n[best_k] = static_cast<uint8_t>(std::clamp(int(bw_n[best_k]) + diff, 0, 255));
      }
      // BLENDINDICES0 (UBYTE4): remap active lanes only; zero inactive lanes.
      const uint8_t* bi_p = src + sm.off_bi;
      const uint8_t rbi[4] = {
          bw_n[0] ? remap_bone(bi_p[0]) : uint8_t{0},
          bw_n[1] ? remap_bone(bi_p[1]) : uint8_t{0},
          bw_n[2] ? remap_bone(bi_p[2]) : uint8_t{0},
          bw_n[3] ? remap_bone(bi_p[3]) : uint8_t{0}};
      PutBe32(dst + 24, static_cast<uint32_t>(bw_n[0]) | (static_cast<uint32_t>(bw_n[1]) << 8) |
                            (static_cast<uint32_t>(bw_n[2]) << 16) |
                            (static_cast<uint32_t>(bw_n[3]) << 24));
      PutBe32(dst + 28, static_cast<uint32_t>(rbi[0]) | (static_cast<uint32_t>(rbi[1]) << 8) |
                            (static_cast<uint32_t>(rbi[2]) << 16) |
                            (static_cast<uint32_t>(rbi[3]) << 24));
    }
    const size_t ibase = g->indices.size();
    g->indices.resize(ibase + sm.info.i_count);
    for (uint32_t ii = 0; ii < sm.info.i_count; ++ii) {
      const uint16_t idx = Le16(ib + static_cast<size_t>(ii) * 2);
      if (idx >= sm.info.v_count) return false;
      g->indices[ibase + ii] = g->base_vertex + idx;
    }
  }

  for (auto& g : groups) {
    if (g.verts.empty() || g.indices.empty()) continue;
    PcModelPart part;
    part.material_hash = g.mat_hash;
    part.target_slot = g.target_slot;
    part.vertex_count = static_cast<uint32_t>(g.verts.size() / 36);
    part.index_count = static_cast<uint32_t>(g.indices.size());
    part.unmapped_bone_count = g.unmapped_bones;
    part.bone_palette = std::move(g.bone_palette);
    part.vertices = std::move(g.verts);
    part.indices = std::move(g.indices);
    out.unmapped_bones += g.unmapped_bones;
    out.parts.push_back(std::move(part));
  }
  // Keep parts sorted by canonical target_slot (0 = tex1 before 2 = tex2).
  std::sort(out.parts.begin(), out.parts.end(), [](const PcModelPart& a, const PcModelPart& b) {
    return a.target_slot < b.target_slot;
  });
  return out.Valid();
}

bool ParsePcWrapMat(const std::vector<uint8_t>& f, std::vector<uint32_t>& tex_hashes) {
  tex_hashes.clear();
  if (f.size() < 0x60 || std::memcmp(f.data(), "WRAP", 4) != 0) return false;
  // External patch table follows the same WRAP layout as mesh: count at 0x30, rel at 0x34.
  const uint32_t ext_count = Le32(f.data() + 0x30);
  const uint32_t ext_rel = Le32(f.data() + 0x34);
  const uint64_t ext_off = 0x34ull + ext_rel;
  if (ext_count > 4096 || ext_off + size_t(ext_count) * 16 > f.size()) return false;
  for (uint32_t i = 0; i < ext_count; ++i) {
    const uint8_t* r = f.data() + ext_off + i * 16ull;
    if (std::memcmp(r, "TEX\0", 4) == 0 || std::memcmp(r, "TEX ", 4) == 0)
      tex_hashes.push_back(Le32(r + 4));
  }
  return !tex_hashes.empty();
}

void Initialize(const std::filesystem::path& mods_root, const std::filesystem::path& game_root,
                const std::filesystem::path& cache_root,
                const std::filesystem::path& legacy_tex_dir) {
  State& s = GetState();
  std::lock_guard lock(s.lock);
  s.mods_root = mods_root;
  s.game_root = game_root;
  s.cache_root = cache_root;
  s.legacy_tex_dir = legacy_tex_dir;
  std::error_code ec;
  if (!s.mods_root.empty()) {
    std::filesystem::create_directories(s.mods_root, ec);
  }
  s.initialized = true;
  RebuildLocked(s);
}

bool IsInitialized() noexcept {
  State& s = GetState();
  std::lock_guard lock(s.lock);
  return s.initialized;
}

std::filesystem::path ModsRoot() {
  State& s = GetState();
  std::lock_guard lock(s.lock);
  return s.mods_root;
}

void Rescan() {
  State& s = GetState();
  std::lock_guard lock(s.lock);
  if (!s.initialized) {
    return;
  }
  RebuildLocked(s);
}

std::vector<ModEntry> ListMods() {
  State& s = GetState();
  std::lock_guard lock(s.lock);
  return s.mods;
}

bool SetModEnabled(const std::string& mod_id, bool enabled) {
  State& s = GetState();
  std::lock_guard lock(s.lock);
  if (!s.initialized) {
    return false;
  }
  bool found = false;
  for (const auto& m : s.mods) {
    if (m.id == mod_id) {
      found = true;
      break;
    }
  }
  if (!found) {
    return false;
  }
  s.enabled_overrides[mod_id] = enabled;
  SaveStateFile(s);
  RebuildLocked(s);
  return true;
}

uint64_t Generation() noexcept {
  return GetState().generation.load(std::memory_order_acquire);
}

bool MightMatchSize(uint32_t base_size, uint32_t total_size) noexcept {
  State& s = GetState();
  if (!s.has_any_mods.load(std::memory_order_acquire)) {
    return false;
  }
  std::lock_guard lock(s.lock);
  if (s.pc_base_sizes.count(base_size) > 0 || s.pc_full_sizes.count(total_size) > 0 ||
      s.raw_sizes.count(total_size) > 0 || s.raw_sizes.count(base_size) > 0) {
    return true;
  }
  return false;
}

std::shared_ptr<const PcTextureReplacement> FindPcReplacement(uint64_t base_hash,
                                                              uint32_t base_size,
                                                              uint64_t full_hash,
                                                              uint32_t total_size) {
  State& s = GetState();
  if (!s.has_any_mods.load(std::memory_order_acquire)) {
    return nullptr;
  }
  std::lock_guard lock(s.lock);
  if (full_hash != 0 && s.pc_full_sizes.count(total_size) > 0) {
    if (auto it = s.pc_by_full_hash.find(full_hash); it != s.pc_by_full_hash.end()) {
      return it->second;
    }
  }
  if (base_hash != 0 && s.pc_base_sizes.count(base_size) > 0) {
    if (auto it = s.pc_by_base_hash.find(base_hash); it != s.pc_by_base_hash.end()) {
      return it->second;
    }
  }
  return nullptr;
}

std::shared_ptr<const PcModelReplacement> FindActiveModel(uint32_t mesh_hash) {
  State& s = GetState();
  if (!s.has_any_mods.load(std::memory_order_acquire)) return nullptr;
  std::lock_guard lock(s.lock);
  if (s.active_models.empty()) return nullptr;
  if (mesh_hash != 0) {
    for (const auto& m : s.active_models) {
      if (m && m->mesh_hash == mesh_hash && m->Valid()) return m;
    }
    return nullptr;
  }
  // Prefer the gameplay Spider-Man rig (ch_spiderman_rvb000) when multiple meshes are loaded.
  for (const auto& m : s.active_models) {
    if (m && m->mesh_hash == 0x8c78caa6u && m->Valid()) return m;
  }
  return s.active_models.front();
}

std::shared_ptr<const std::vector<uint8_t>> FindRawReplacement(uint64_t hash,
                                                               uint32_t expected_size) {
  State& s = GetState();
  if (!s.has_any_mods.load(std::memory_order_acquire)) {
    return nullptr;
  }
  std::lock_guard lock(s.lock);
  auto pit = s.raw_paths.find(hash);
  if (pit == s.raw_paths.end() || pit->second.second != expected_size) {
    return nullptr;
  }
  auto& slot = s.raw_loaded[hash];
  if (!slot) {
    auto buf = std::make_shared<std::vector<uint8_t>>();
    if (!ReadWholeFile(pit->second.first, *buf) || buf->size() != expected_size) {
      s.raw_paths.erase(pit);
      return nullptr;
    }
    slot = std::move(buf);
  }
  return slot;
}

}  // namespace wos::mods
