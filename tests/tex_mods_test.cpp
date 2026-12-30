// Tests for .wosmod/texture-folder classification: texture-only mods stay enabled, while .tex
// files in a pack that also ships .mesh/.mat overrides are skipped so a model mod's re-unwrapped
// atlas is never applied to the stock mesh.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "wos/tex_mods.h"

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

void WriteFile(const std::filesystem::path& path, const std::vector<uint8_t>& bytes) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
}

void WriteFile(const std::filesystem::path& path, const std::string& text) {
  WriteFile(path, std::vector<uint8_t>(text.begin(), text.end()));
}

std::vector<uint8_t> MakeStoreZip(
    const std::vector<std::pair<std::string, std::string>>& entries) {
  std::vector<uint8_t> out;
  struct CentralEntry {
    std::string name;
    uint32_t offset = 0;
    uint32_t size = 0;
  };
  std::vector<CentralEntry> central;
  for (const auto& [name, data] : entries) {
    const uint32_t offset = static_cast<uint32_t>(out.size());
    PutU32(out, 0x04034B50u);
    PutU16(out, 20);  // version needed
    PutU16(out, 0);   // flags
    PutU16(out, 0);   // STORE
    PutU16(out, 0);   // time
    PutU16(out, 0);   // date
    PutU32(out, 0);   // crc32 (reader does not validate)
    PutU32(out, static_cast<uint32_t>(data.size()));
    PutU32(out, static_cast<uint32_t>(data.size()));
    PutU16(out, static_cast<uint16_t>(name.size()));
    PutU16(out, 0);  // extra length
    out.insert(out.end(), name.begin(), name.end());
    out.insert(out.end(), data.begin(), data.end());
    central.push_back({name, offset, static_cast<uint32_t>(data.size())});
  }
  const uint32_t cd_offset = static_cast<uint32_t>(out.size());
  for (const auto& c : central) {
    PutU32(out, 0x02014B50u);
    PutU16(out, 20);  // version made by
    PutU16(out, 20);  // version needed
    PutU16(out, 0);   // flags
    PutU16(out, 0);   // STORE
    PutU16(out, 0);   // time
    PutU16(out, 0);   // date
    PutU32(out, 0);   // crc32
    PutU32(out, c.size);
    PutU32(out, c.size);
    PutU16(out, static_cast<uint16_t>(c.name.size()));
    PutU16(out, 0);  // extra
    PutU16(out, 0);  // comment
    PutU16(out, 0);  // disk start
    PutU16(out, 0);  // internal attrs
    PutU32(out, 0);  // external attrs
    PutU32(out, c.offset);
    out.insert(out.end(), c.name.begin(), c.name.end());
  }
  const uint32_t cd_size = static_cast<uint32_t>(out.size()) - cd_offset;
  PutU32(out, 0x06054B50u);
  PutU16(out, 0);  // disk
  PutU16(out, 0);  // cd disk
  PutU16(out, static_cast<uint16_t>(central.size()));
  PutU16(out, static_cast<uint16_t>(central.size()));
  PutU32(out, cd_size);
  PutU32(out, cd_offset);
  PutU16(out, 0);  // comment length
  return out;
}

const wos::mods::ModEntry* FindMod(const std::vector<wos::mods::ModEntry>& mods,
                                   const std::string& id) {
  auto it = std::find_if(mods.begin(), mods.end(),
                         [&](const auto& m) { return m.id == id; });
  return it == mods.end() ? nullptr : &*it;
}

void Run() {
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const std::filesystem::path root =
      std::filesystem::temp_directory_path() /
      ("wos_tex_mods_test_" + std::to_string(stamp));
  const std::filesystem::path mods_root = root / "mods";
  const std::filesystem::path game_root = root / "game";
  const std::filesystem::path cache_root = root / "cache";
  std::filesystem::create_directories(mods_root);
  std::filesystem::create_directories(game_root);

  const std::string meta_texture = R"({"name":"Texture Mod","type":"Texture"})";
  const std::string meta_model = R"({"name":"Model Mod","type":"Model"})";
  const std::string megacity_tex =
      "MEGACITY/_F029.0xEE185533.MEGACITY.pcapk/"
      "0xEC7B3775.spiderman_redsuit_tex1_dif.wrap.wrap.tex";
  const std::string game_tex =
      "GAME/_0x003A261A.Game.pcapk/0x713FEF05.ui_hud_hero_red.wrap.wrap.tex";
  const std::string megacity_mesh =
      "MEGACITY/_F029.0xEE185533.MEGACITY.pcapk/0x8C78CAA6.ch_spiderman_rvb000.wrap.mesh";
  const std::string megacity_mat =
      "MEGACITY/_F029.0xEE185533.MEGACITY.pcapk/0x1BB85418.ch_spiderman_rvbtex1.wrap.mat";

  WriteFile(mods_root / "a_texture.wosmod",
            MakeStoreZip({
                {"mod.wosmeta", meta_texture},
                {megacity_tex, "texture"},
                {game_tex, "texture"},
            }));
  WriteFile(mods_root / "b_model.wosmod",
            MakeStoreZip({
                {"mod.wosmeta", meta_model},
                {megacity_mesh, "mesh"},
                {megacity_mat, "mat"},
                {megacity_tex, "texture"},
                {game_tex, "texture"},
            }));

  // Extracted model folder: same pack layout.
  const std::filesystem::path model_dir = mods_root / "c_model_folder";
  WriteFile(model_dir / "mod.wosmeta", meta_model);
  WriteFile(model_dir / megacity_mesh, "mesh");
  WriteFile(model_dir / megacity_tex, "texture");

  // Extracted model folder without pcapk paths: conservatively skip all of its textures.
  const std::filesystem::path flat_model_dir = mods_root / "d_flat_model_folder";
  WriteFile(flat_model_dir / "mod.wosmeta", meta_model);
  WriteFile(flat_model_dir / "skin.mesh", "mesh");
  WriteFile(flat_model_dir / "skin.tex", "texture");

  wos::mods::Initialize(mods_root, game_root, cache_root);
  const auto mods = wos::mods::ListMods();

  if (const auto* m = FindMod(mods, "a_texture.wosmod")) {
    Check(m->model_override_count == 0, "texture mod has no model overrides");
    Check(m->skipped_count == 0, "texture mod skips no textures");
    Check(m->texture_count == 2, "texture mod counts both textures");
  } else {
    Check(false, "texture mod is listed");
  }

  if (const auto* m = FindMod(mods, "b_model.wosmod")) {
    Check(m->type == "Model", "model zip keeps metadata type");
    Check(m->model_override_count == 2, "model zip detects mesh and material overrides");
    Check(m->texture_count == 2, "model zip counts both textures");
    Check(m->skipped_count == 1, "model zip skips only the mesh pack texture");
    Check(m->matched_count == 0, "skipped model texture is not matched/applied");
  } else {
    Check(false, "model zip is listed");
  }

  if (const auto* m = FindMod(mods, "c_model_folder")) {
    Check(m->model_override_count == 1, "model folder detects mesh override");
    Check(m->texture_count == 1, "model folder counts texture");
    Check(m->skipped_count == 1, "model folder skips same-pack texture");
  } else {
    Check(false, "model folder is listed");
  }

  if (const auto* m = FindMod(mods, "d_flat_model_folder")) {
    Check(m->model_override_count == 1, "flat model folder detects mesh override");
    Check(m->texture_count == 1, "flat model folder counts texture");
    Check(m->skipped_count == 1, "flat model folder conservatively skips texture");
  } else {
    Check(false, "flat model folder is listed");
  }

  std::error_code ec;
  std::filesystem::remove_all(root, ec);
}

}  // namespace

int main() {
  Run();
  if (g_failures) {
    std::fprintf(stderr, "%d tex_mods test(s) failed\n", g_failures);
    return 1;
  }
  std::printf("wos_tex_mods_test: all checks passed\n");
  return 0;
}
