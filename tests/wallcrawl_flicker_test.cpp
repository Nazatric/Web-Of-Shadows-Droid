// Regression guards for the wall-crawl black-3D-frame flicker:
// 1. The slimmed 539fc9f00bfb0b9c tonemap shader must keep all three texture fetches. Dropping
//    the 1x1 exposure fetch leaves %149.w as the VS-interpolated fragment input .w, which crosses
//    zero during wall-crawl camera motion and turns the tonemap output black behind the HUD.
// 2. 1x1 exposure resolves (Extra.z == 3) must use the full blit shader, whose mode 3 maps
//    NaN -> 0.4 and clamps to >= 0.02. blit_fast_ps only implements the 7e3 clamp (NaN -> 0),
//    which lets the exposure texture become 0 and black out the 3D scene behind the HUD.

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

#ifndef WOS_SOURCE_DIR
#define WOS_SOURCE_DIR "."
#endif

namespace {

int g_failures = 0;

std::string ReadFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    std::fprintf(stderr, "FAIL: cannot read %s\n", path.c_str());
    ++g_failures;
    return {};
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

bool Contains(const std::string& haystack, const char* needle) {
  return haystack.find(needle) != std::string::npos;
}

void Check(bool ok, const char* what) {
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}

}  // namespace

int main() {
  const std::string root = WOS_SOURCE_DIR;

  const std::string guest = ReadFile(
      root + "/src/gpu/native/renderer/src/gpu/shaders/guest_shaders.cpp");
  const std::string slim_fn = "GetSlimPixelShaderByHash";
  const size_t slim_pos = guest.find(slim_fn);
  Check(slim_pos != std::string::npos, "guest_shaders.cpp keeps GetSlimPixelShaderByHash");
  if (slim_pos != std::string::npos) {
    const size_t next_fn = guest.find("\nplume::RenderShader *", slim_pos + slim_fn.size());
    const std::string body = guest.substr(slim_pos, next_fn - slim_pos);
    Check(Contains(body, "StripDeadBiasSintSrgb(decoded)"),
          "slim shader still runs StripDeadBiasSintSrgb");
    Check(!Contains(body, "kFastTonemap539fc9f0Hash"),
          "slim shader no longer drops the 539fc9f0 exposure fetch");
  }
  // The erroneous drop pass declared this identifier; it must not return.
  Check(!Contains(guest, "dead_sample"), "erroneous 539fc9f0 fetch-drop pass is gone");

  const std::string resolve =
      ReadFile(root + "/src/gpu/native/renderer/src/gpu/resolve.cpp");
  const std::string fast_gate = "const bool use_fast_blit =";
  const size_t gate_pos = resolve.find(fast_gate);
  Check(gate_pos != std::string::npos, "resolve.cpp defines use_fast_blit");
  if (gate_pos != std::string::npos) {
    const size_t end = resolve.find(';', gate_pos);
    const std::string cond = resolve.substr(gate_pos, end - gate_pos);
    Check(Contains(cond, "!clampExposure1x1"),
          "1x1 exposure resolves skip the fast blit pipeline");
  }

  const std::string full_blit = ReadFile(
      root + "/src/gpu/native/renderer/src/gpu/shaders/hlsl/blit_ps.hlsl");
  Check(Contains(full_blit, "Extra.z > 2.5"), "full blit has exposure clamp mode 3");
  Check(Contains(full_blit, "0.4, 0.4, 0.4"),
        "full blit mode 3 maps NaN exposure to 0.4");
  Check(Contains(full_blit, "clamp(rgb, 0.02, 31.875)"),
        "full blit mode 3 keeps exposure >= 0.02");
  Check(Contains(full_blit, "1/t2.w in"),
        "full blit documents the 1x1 exposure divide-by-zero contract");

  if (g_failures) {
    std::fprintf(stderr, "%d wall-crawl flicker regression check(s) failed\n", g_failures);
    return 1;
  }
  std::printf("wallcrawl_flicker_test: ok\n");
  return 0;
}
