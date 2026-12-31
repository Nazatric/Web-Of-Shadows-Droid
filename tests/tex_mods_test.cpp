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


void SetU16(std::vector<uint8_t>& b, size_t off, uint16_t v) {
  b[off] = static_cast<uint8_t>(v);
  b[off + 1] = static_cast<uint8_t>(v >> 8);
}
void SetU32(std::vector<uint8_t>& b, size_t off, uint32_t v) {
  b[off] = static_cast<uint8_t>(v);
  b[off + 1] = static_cast<uint8_t>(v >> 8);
  b[off + 2] = static_cast<uint8_t>(v >> 16);
  b[off + 3] = static_cast<uint8_t>(v >> 24);
}

// Minimal one-submesh PC WRAP .mesh (3 vertices, 1 triangle) in the observed layout.
std::vector<uint8_t> BuildMinimalPcMesh() {
  constexpr size_t kC0 = 0x100;
  constexpr size_t kC0Size = 0x200;
  constexpr size_t kC1 = kC0 + kC0Size;
  constexpr size_t kC1Size = 3 * 48 + 2 + 3 * 2;
  std::vector<uint8_t> b(kC1 + kC1Size, 0);
  std::memcpy(b.data(), "WRAP", 4);
  SetU32(b, 0x0c, 2);                  // two components
  SetU32(b, 0x14, kC0Size);            // comp0 size
  SetU32(b, 0x18, kC0 - 0x18);         // comp0 rel (payload = 0x18 + rel)
  SetU32(b, 0x1c, kC1Size);            // comp1 size
  SetU32(b, 0x20, kC1 - 0x20);         // comp1 rel (payload = 0x20 + rel)
  SetU32(b, 0x30, 1);                  // one external patch
  SetU32(b, 0x34, 0x50 - 0x34);        // external table at 0x50
  std::memcpy(b.data() + 0x50, "MAT\0", 4);
  SetU32(b, 0x54, 0x11223344u);        // material hash
  SetU32(b, 0x58, 0xFFFFFFFFu);
  SetU32(b, 0x5c, (kC0 + 0x70 + 0x20) - (0x50 + 12));  // target MeshInfo+0x20
  SetU32(b, kC0 + 0x04, 0xAABBCCDDu);  // mesh hash
  // MeshInfo at comp0+0x70: vertex count 3, index count 3.
  SetU32(b, kC0 + 0x70 + 0x20, 0x11223344u);
  SetU32(b, kC0 + 0x70 + 0x34, 3);
  SetU32(b, kC0 + 0x70 + 0x44, 3);
  // Schema: {u16 offset, u16 type, u16 usage, u8 idx, u8 terminator(0xFF on last)}.
  const uint16_t schema[8][3] = {
      {0, 15, 5}, {4, 16, 6}, {12, 10, 0}, {20, 16, 3},
      {28, 4, 10}, {32, 8, 1}, {36, 5, 2}, {40, 16, 7}};
  for (int i = 0; i < 8; ++i) {
    const size_t r = kC0 + 0xf4 + static_cast<size_t>(i) * 8;
    SetU16(b, r + 0, schema[i][0]);
    SetU16(b, r + 2, schema[i][1]);
    SetU16(b, r + 4, schema[i][2]);
    if (i == 7) b[r + 7] = 0xFF;
  }
  // Three vertices: UV/tangent/position/normal/color/weights/indices/binormal.
  for (int v = 0; v < 3; ++v) {
    const size_t o = kC1 + static_cast<size_t>(v) * 48;
    SetU16(b, o + 0, 0x3C00);      // uv.u = 1.0 half
    SetU16(b, o + 2, 0x3800);      // uv.v = 0.5 half
    SetU16(b, o + 20 + 0, 0x3C00); // normal.x = 1.0 half
    SetU32(b, o + 28, 0xFFFFFFFFu);
    b[o + 32] = 200;
    b[o + 36] = static_cast<uint8_t>(v);
  }
  // Vertices 144 bytes, 2-byte pad, indices (0,1,2) LE16.
  const size_t ib = kC1 + 3 * 48 + 2;
  SetU16(b, ib + 0, 0);
  SetU16(b, ib + 2, 1);
  SetU16(b, ib + 4, 2);
  return b;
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

  // Valid converted PC mesh folder: textures in that pack are no longer skipped.
  const std::filesystem::path valid_model_dir = mods_root / "e_valid_model_folder";
  WriteFile(valid_model_dir / "mod.wosmeta", meta_model);
  WriteFile(valid_model_dir / megacity_mesh, BuildMinimalPcMesh());
  WriteFile(valid_model_dir / megacity_tex, "texture");

  {
    wos::mods::PcModelReplacement model;
    const auto mesh = BuildMinimalPcMesh();
    Check(wos::mods::ParsePcWrapMesh(mesh, megacity_mesh, "unit", model),
          "minimal PC WRAP mesh parses");
    Check(model.Valid() && model.parts.size() == 1, "minimal mesh has one material group");
    Check(model.parts.size() == 1 && model.parts[0].vertex_count == 3 &&
              model.parts[0].index_count == 3,
          "minimal mesh counts match");
    if (!model.parts.empty()) {
      Check(model.parts[0].indices.size() == 3 && model.parts[0].indices[0] == 0 &&
                model.parts[0].indices[1] == 1 && model.parts[0].indices[2] == 2,
            "minimal mesh indices converted to triangle list");
      Check(model.parts[0].vertices.size() == 3 * 36, "minimal mesh vertices converted to stride 36");
      // UV half BE at +0: 1.0 half = 0x3C00, 0.5 half = 0x3800.
      Check(model.parts[0].vertices[0] == 0x3C && model.parts[0].vertices[1] == 0x00 &&
                model.parts[0].vertices[2] == 0x38 && model.parts[0].vertices[3] == 0x00,
            "UV halves stored big-endian");
      // Normal DEC3N: x=511 low 10 bits, written BE (0x000001ff -> bytes 00 00 01 ff).
      Check(model.parts[0].vertices[16] == 0x00 && model.parts[0].vertices[17] == 0x00 &&
                model.parts[0].vertices[18] == 0x01 && model.parts[0].vertices[19] == 0xFF,
            "normal packed as DEC3N big-endian");
    }
  }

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

  if (const auto* m = FindMod(mods, "e_valid_model_folder")) {
    Check(m->model_override_count == 1, "valid model folder detects mesh override");
    Check(m->model_applied_count == 1, "valid model folder applies converted mesh");
    Check(m->texture_count == 1, "valid model folder counts texture");
    Check(m->skipped_count == 0, "valid model folder no longer skips its textures");
  } else {
    Check(false, "valid model folder is listed");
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
