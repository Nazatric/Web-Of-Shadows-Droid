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
#include <tuple>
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
std::vector<uint8_t> BuildMinimalPcMesh(uint32_t pad_mode = 2, uint32_t mesh_hash = 0xAABBCCDDu,
                                        uint32_t mat_hash = 0x11223344u,
                                        uint8_t raw_w0 = 200, uint8_t raw_w1 = 55) {
  // pad_mode: 0 = tight (no pad), 1 = 2-byte pad at comp1 start, 2 = 2-byte pad after verts,
  // 3 = 2-byte pad after indices
  constexpr size_t kC0 = 0x100;
  constexpr size_t kC0Size = 0x200;
  constexpr size_t kC1 = kC0 + kC0Size;
  const size_t pad_bytes = (pad_mode == 0) ? 0 : 2;
  const size_t kC1Size = 3 * 48 + pad_bytes + 3 * 2;
  std::vector<uint8_t> b(kC1 + kC1Size, 0);
  std::memcpy(b.data(), "WRAP", 4);
  SetU32(b, 0x0c, 2);                  // two components
  SetU32(b, 0x14, kC0Size);            // comp0 size
  SetU32(b, 0x18, kC0 - 0x18);         // comp0 rel (payload = 0x18 + rel)
  SetU32(b, 0x1c, static_cast<uint32_t>(kC1Size));  // comp1 size
  SetU32(b, 0x20, kC1 - 0x20);         // comp1 rel (payload = 0x20 + rel)
  SetU32(b, 0x30, 1);                  // one external patch
  SetU32(b, 0x34, 0x50 - 0x34);        // external table at 0x50
  std::memcpy(b.data() + 0x50, "MAT\0", 4);
  SetU32(b, 0x54, mat_hash);           // material hash
  SetU32(b, 0x58, 0xFFFFFFFFu);
  SetU32(b, 0x5c, (kC0 + 0x70 + 0x20) - (0x50 + 12));  // target MeshInfo+0x20
  SetU32(b, kC0 + 0x04, mesh_hash);    // mesh hash
  // MeshInfo at comp0+0x70: pBones=0x34, bone_count=3, vertex count 3, index count 3.
  SetU32(b, kC0 + 0x70 + 0x20, mat_hash);
  SetU32(b, kC0 + 0x70 + 0x24, 0x34u);
  SetU32(b, kC0 + 0x70 + 0x28, 3u);
  SetU32(b, kC0 + 0x70 + 0x34, 3);
  SetU32(b, kC0 + 0x70 + 0x44, 3);
  // Bone palette [3, 32, 75] (includes extra cross-palette bones 32 and 75).
  SetU16(b, kC0 + 0x70 + 0x58 + 0, 3);
  SetU16(b, kC0 + 0x70 + 0x58 + 2, 32);
  SetU16(b, kC0 + 0x70 + 0x58 + 4, 75);
  // Schema placed directly after the bone table (4-byte aligned).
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
  const size_t vb = kC1 + ((pad_mode == 1) ? 2 : 0);
  // Three vertices: UV/tangent/position/normal/color/weights/indices/binormal.
  for (int v = 0; v < 3; ++v) {
    const size_t o = vb + static_cast<size_t>(v) * 48;
    SetU16(b, o + 0, 0x3C00);      // uv.u = 1.0 half
    SetU16(b, o + 2, 0x3800);      // uv.v = 0.5 half
    SetU16(b, o + 20 + 0, 0x3C00); // normal.x = 1.0 half
    SetU32(b, o + 28, 0xFFFFFFFFu);
    b[o + 32] = raw_w0;
    b[o + 33] = raw_w1;
    b[o + 36] = static_cast<uint8_t>(v);
    b[o + 37] = 0;
    b[o + 38] = 2;  // inactive bone lane should be zeroed on conversion
  }
  const size_t ib = vb + 3 * 48 + ((pad_mode == 2) ? 2 : 0);
  SetU16(b, ib + 0, 0);
  SetU16(b, ib + 2, 1);
  SetU16(b, ib + 4, 2);
  return b;
}

// Two-submesh PC WRAP .mesh with tex2 listed BEFORE tex1 to verify material-hash slot ordering.
std::vector<uint8_t> BuildReversedTwoMatSuitMesh(uint32_t mesh_hash, uint32_t mat_tex1,
                                                 uint32_t mat_tex2) {
  constexpr size_t kC0 = 0x100;
  constexpr size_t kC0Size = 0x300;
  constexpr size_t kC1 = kC0 + kC0Size;
  constexpr size_t kC1Size = 2 * (3 * 48 + 3 * 2) + 2;
  std::vector<uint8_t> b(kC1 + kC1Size, 0);
  std::memcpy(b.data(), "WRAP", 4);
  SetU32(b, 0x0c, 2);
  SetU32(b, 0x14, kC0Size);
  SetU32(b, 0x18, kC0 - 0x18);
  SetU32(b, 0x1c, static_cast<uint32_t>(kC1Size));
  SetU32(b, 0x20, kC1 - 0x20);
  SetU32(b, 0x30, 2);
  SetU32(b, 0x34, 0x50 - 0x34);
  const uint32_t infos[2] = {0x70, 0x180};
  const uint32_t mats[2] = {mat_tex2, mat_tex1};  // intentionally reversed!
  for (int i = 0; i < 2; ++i) {
    const size_t e = 0x50 + static_cast<size_t>(i) * 16;
    std::memcpy(b.data() + e, "MAT\0", 4);
    SetU32(b, e + 4, mats[i]);
    SetU32(b, e + 8, 0xFFFFFFFFu);
    SetU32(b, e + 12, static_cast<uint32_t>((kC0 + infos[i] + 0x20) - (e + 12)));
  }
  SetU32(b, kC0 + 0x04, mesh_hash);
  const uint16_t schema[8][3] = {
      {0, 15, 5}, {4, 16, 6}, {12, 10, 0}, {20, 16, 3},
      {28, 4, 10}, {32, 8, 1}, {36, 5, 2}, {40, 16, 7}};
  // sub0 (tex2): bones [3, 5, 70] -> remapped [2, 26, 17]
  // sub1 (tex1): bones [3, 32, 75] -> remapped [3, 48, 54]
  const uint16_t palettes[2][3] = {{3, 5, 70}, {3, 32, 75}};
  for (int i = 0; i < 2; ++i) {
    const size_t bi = kC0 + infos[i];
    SetU32(b, bi + 0x20, mats[i]);
    SetU32(b, bi + 0x24, 0x34u);
    SetU32(b, bi + 0x28, 3u);
    SetU32(b, bi + 0x34, 3u);
    SetU32(b, bi + 0x44, 3u);
    for (int k = 0; k < 3; ++k) SetU16(b, bi + 0x58 + k * 2, palettes[i][k]);
    const size_t sch = bi + 0x64;
    for (int s = 0; s < 8; ++s) {
      const size_t r = sch + static_cast<size_t>(s) * 8;
      SetU16(b, r + 0, schema[s][0]);
      SetU16(b, r + 2, schema[s][1]);
      SetU16(b, r + 4, schema[s][2]);
      if (s == 7) b[r + 7] = 0xFF;
    }
  }
  size_t cur = kC1;
  for (int i = 0; i < 2; ++i) {
    for (int v = 0; v < 3; ++v) {
      const size_t o = cur + static_cast<size_t>(v) * 48;
      SetU16(b, o + 0, 0x3C00);
      SetU16(b, o + 2, 0x3800);
      SetU16(b, o + 20, 0x3C00);
      SetU32(b, o + 28, 0xFFFFFFFFu);
      b[o + 32] = 255;
      b[o + 36] = static_cast<uint8_t>(v);
    }
    cur += 3 * 48;
    if (i == 0) cur += 2;  // 2-byte pad after sub0 verts
    SetU16(b, cur + 0, 0);
    SetU16(b, cur + 2, 1);
    SetU16(b, cur + 4, 2);
    cur += 3 * 2;
  }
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
      // Inactive blend index lane 2 must be zeroed.
      Check(model.parts[0].vertices[29] == 0, "inactive bone index lane zeroed");
    }
  }

  // Test padding auto-detection modes (tight / start / after-verts).
  for (uint32_t pm : {0u, 1u, 2u}) {
    wos::mods::PcModelReplacement model;
    const auto mesh = BuildMinimalPcMesh(pm);
    Check(wos::mods::ParsePcWrapMesh(mesh, megacity_mesh, "unit", model),
          "PC WRAP mesh parses across pad modes");
    Check(model.Valid() && model.parts.size() == 1 && model.parts[0].vertex_count == 3,
          "pad mode vertex count matches");
  }

  // Test malformed/truncated rejection.
  {
    wos::mods::PcModelReplacement model;
    auto bad = BuildMinimalPcMesh(2);
    bad.resize(bad.size() / 2);
    Check(!wos::mods::ParsePcWrapMesh(bad, megacity_mesh, "unit", model),
          "truncated PC WRAP mesh rejected cleanly");
  }

  // Test blend weight normalization when weights don't sum to 255.
  {
    wos::mods::PcModelReplacement model;
    const auto mesh = BuildMinimalPcMesh(0, 0xAABBCCDDu, 0x11223344u, 60, 40);
    Check(wos::mods::ParsePcWrapMesh(mesh, megacity_mesh, "unit", model),
          "unnormalized blend-weight mesh parses");
    if (!model.parts.empty()) {
      // Guest BE u32 at +24: bytes [27,26,25,24] = [w0,w1,w2,w3].
      const int sum = int(model.parts[0].vertices[27]) + int(model.parts[0].vertices[26]) +
                      int(model.parts[0].vertices[25]) + int(model.parts[0].vertices[24]);
      Check(sum == 255, "blend weights normalized to sum 255");
    }
  }

  // Test reversed material order + full bone remapping for both rvb000 and rvbigc000.
  for (const auto& [mh, m1, m2] : std::vector<std::tuple<uint32_t, uint32_t, uint32_t>>{
           {0x8c78caa6u, 0x1bb85418u, 0x1bb85419u},
           {0xd18daa59u, 0x03692a2bu, 0x03692a2cu}}) {
    wos::mods::PcModelReplacement model;
    const auto mesh = BuildReversedTwoMatSuitMesh(mh, m1, m2);
    Check(wos::mods::ParsePcWrapMesh(mesh, megacity_mesh, "unit", model),
          "reversed two-material suit mesh parses");
    Check(model.unmapped_bones == 0, "all suit bone IDs mapped without fallback");
    const auto* p0 = model.PartForSlot(0);
    const auto* p2 = model.PartForSlot(2);
    Check(p0 != nullptr && p0->material_hash == m1, "PartForSlot(0) always returns tex1");
    Check(p2 != nullptr && p2->material_hash == m2, "PartForSlot(2) always returns tex2");
    if (p0 && p0->vertex_count == 3) {
      // tex1 bones [3, 32, 75] -> slots [3, 48, 54] stored at BE u32 +28 (lane 0 at byte +31).
      Check(p0->vertices[0 * 36 + 31] == 3, "tex1 bone 3 -> slot 3");
      Check(p0->vertices[1 * 36 + 31] == 48, "tex1 extra bone 32 -> slot 48");
      Check(p0->vertices[2 * 36 + 31] == 54, "tex1 extra bone 75 -> slot 54");
    }
    if (p2 && p2->vertex_count == 3) {
      // tex2 bones [3, 5, 70] -> slots [2, 26, 17] stored at BE u32 +28 (lane 0 at byte +31).
      Check(p2->vertices[0 * 36 + 31] == 2, "tex2 bone 3 -> slot 2");
      Check(p2->vertices[1 * 36 + 31] == 26, "tex2 extra bone 5 (head) -> slot 26");
      Check(p2->vertices[2 * 36 + 31] == 17, "tex2 bone 70 (thigh) -> slot 17");
    }
  }

  // Test FindActiveModel(mesh_hash) lookup & deduplication of repeated rvbigc000 entries.
  const std::string igc_mesh_a =
      "ACT4_FINALE/_0x646E04DA.act4_finale.pcapk/0xD18DAA59.ch_spiderman_rvbigc000.wrap.mesh";
  const std::string igc_mesh_b =
      "ACT4_MEGA_VENOM/_0xFADE18E9.act4_mega_venom.pcapk/0xD18DAA59.ch_spiderman_rvbigc000.wrap.mesh";
  WriteFile(mods_root / "f_multi_mesh.wosmod",
            MakeStoreZip({
                {"mod.wosmeta", meta_model},
                {igc_mesh_a, std::string(reinterpret_cast<const char*>(
                                 BuildReversedTwoMatSuitMesh(0xd18daa59u, 0x03692a2bu, 0x03692a2cu).data()),
                             BuildReversedTwoMatSuitMesh(0xd18daa59u, 0x03692a2bu, 0x03692a2cu).size())},
                {igc_mesh_b, std::string(reinterpret_cast<const char*>(
                                 BuildReversedTwoMatSuitMesh(0xd18daa59u, 0x03692a2bu, 0x03692a2cu).data()),
                             BuildReversedTwoMatSuitMesh(0xd18daa59u, 0x03692a2bu, 0x03692a2cu).size())},
                {megacity_mesh, std::string(reinterpret_cast<const char*>(
                                    BuildReversedTwoMatSuitMesh(0x8c78caa6u, 0x1bb85418u, 0x1bb85419u).data()),
                                BuildReversedTwoMatSuitMesh(0x8c78caa6u, 0x1bb85418u, 0x1bb85419u).size())},
            }));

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

  if (const auto* m = FindMod(mods, "f_multi_mesh.wosmod")) {
    Check(m->model_override_count == 3, "multi-mesh zip counts all 3 mesh entries");
    Check(m->model_applied_count == 2, "duplicate rvbigc000 mesh hash is deduplicated");
  } else {
    Check(false, "multi-mesh zip is listed");
  }
  {
    const auto rvb = wos::mods::FindActiveModel(0x8c78caa6u);
    const auto igc = wos::mods::FindActiveModel(0xd18daa59u);
    const auto def = wos::mods::FindActiveModel();
    Check(rvb != nullptr && rvb->mesh_hash == 0x8c78caa6u, "FindActiveModel(rvb000) works");
    Check(igc != nullptr && igc->mesh_hash == 0xd18daa59u, "FindActiveModel(rvbigc000) works");
    Check(def != nullptr && def->mesh_hash == 0x8c78caa6u, "FindActiveModel() prefers rvb000");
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
