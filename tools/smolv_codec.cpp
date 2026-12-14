// Batch SMOL-V <-> SPIR-V codec used by scripts/shaders/optimize_shader_cache.py.
//
// The guest shader cache (assets/shaders/wos_shader_cache.cpp.gz) stores every
// XenosRecomp module as SMOL-V. To run spirv-opt / spirv-val over the modules
// offline we decode them to plain SPIR-V, optimize, validate and re-encode.
// Doing the codec in C++ reuses the exact smolv.cpp the runtime decodes with.
//
// Usage:
//   smolv_codec decode <list.txt>   # each line: <in.smolv>\t<out.spv>
//   smolv_codec encode <list.txt>   # each line: <in.spv>\t<out.smolv>
//
// A line whose destination cannot be written or whose input is malformed makes
// the tool exit non-zero; the Python driver treats that module as unoptimized.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "smolv.h"

namespace {

bool ReadFile(const std::string& path, std::vector<uint8_t>& out) {
  std::ifstream f(path, std::ios::binary | std::ios::ate);
  if (!f) return false;
  const std::streamoff size = f.tellg();
  if (size < 0) return false;
  out.resize(static_cast<size_t>(size));
  f.seekg(0);
  if (size > 0 && !f.read(reinterpret_cast<char*>(out.data()), size)) return false;
  return true;
}

bool WriteFile(const std::string& path, const uint8_t* data, size_t size) {
  std::ofstream f(path, std::ios::binary | std::ios::trunc);
  if (!f) return false;
  if (size > 0) f.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
  return f.good();
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 3) {
    std::fprintf(stderr, "usage: %s decode|encode <list.txt>\n", argv[0]);
    return 2;
  }
  const bool decode = std::strcmp(argv[1], "decode") == 0;
  const bool encode = std::strcmp(argv[1], "encode") == 0;
  if (!decode && !encode) {
    std::fprintf(stderr, "unknown mode '%s' (expected decode or encode)\n", argv[1]);
    return 2;
  }
  std::ifstream list(argv[2]);
  if (!list) {
    std::fprintf(stderr, "cannot open list %s\n", argv[2]);
    return 2;
  }
  std::string line;
  size_t ok = 0, failed = 0;
  while (std::getline(list, line)) {
    if (line.empty()) continue;
    const size_t tab = line.find('\t');
    if (tab == std::string::npos) {
      ++failed;
      continue;
    }
    const std::string in_path = line.substr(0, tab);
    const std::string out_path = line.substr(tab + 1);
    std::vector<uint8_t> input;
    if (!ReadFile(in_path, input) || input.empty()) {
      std::fprintf(stderr, "read failed: %s\n", in_path.c_str());
      ++failed;
      continue;
    }
    bool good = false;
    if (decode) {
      const size_t decoded_size = smolv::GetDecodedBufferSize(input.data(), input.size());
      if (decoded_size > 0) {
        std::vector<uint8_t> out(decoded_size);
        good = smolv::Decode(input.data(), input.size(), out.data(), out.size());
        if (good) good = WriteFile(out_path, out.data(), out.size());
      }
    } else {
      smolv::ByteArray out;
      good = smolv::Encode(input.data(), input.size(), out, smolv::kEncodeFlagNone);
      if (good) good = WriteFile(out_path, out.data(), out.size());
    }
    if (good) {
      ++ok;
    } else {
      std::fprintf(stderr, "%s failed: %s\n", decode ? "decode" : "encode", in_path.c_str());
      ++failed;
    }
  }
  std::printf("%s: %zu ok, %zu failed\n", decode ? "decode" : "encode", ok, failed);
  return failed == 0 ? 0 : 1;
}
