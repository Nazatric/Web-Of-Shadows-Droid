#include "wos/tex_mods.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include <zlib.h>

#include "wos/asset_pack.h"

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
      auto record_model_override = [&](std::string_view path) {
        ++mod.model_override_count;
        std::string pack = PackNameFromEntry(path);
        if (!pack.empty()) {
          model_override_packs.insert(std::move(pack));
        }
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
            }
          }
          // 2. Index .tex replacements. Textures in a pack with model mesh/material overrides use
          //    that model's UV layout and cannot be applied to the stock mesh.
          for (const auto& ze : zip.Entries()) {
            if (!EndsWithInsensitive(ze.name, ".tex")) {
              continue;
            }
            const bool skip_model = ShouldSkipModelTexture(
                PackNameOrFallback(ze.name), model_override_packs, mod.model_override_count > 0);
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
          }
        }
        for (const auto& fe : std::filesystem::recursive_directory_iterator(entry.path(), ec)) {
          if (!fe.is_regular_file(ec)) {
            continue;
          }
          const std::string rel = fe.path().string();
          if (EndsWithInsensitive(rel, ".tex")) {
            const bool skip_model = ShouldSkipModelTexture(
                PackNameOrFallback(rel), model_override_packs, mod.model_override_count > 0);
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

  const bool any =
      !s.pc_by_base_hash.empty() || !s.pc_by_full_hash.empty() || !s.raw_paths.empty();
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
