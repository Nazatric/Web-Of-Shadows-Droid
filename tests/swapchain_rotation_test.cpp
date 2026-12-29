#include <cassert>
#include <cmath>
#include <cstdio>

#include "gpu/native/renderer/src/gpu/swapchain_rotation.h"

using namespace eot::gpu;

static bool Near(float a, float b) { return std::fabs(a - b) < 1e-5f; }

static void TestMappings() {
  assert(VkTransformToRotation(0x1) == SwapchainRotation::Identity);
  assert(VkTransformToRotation(0x2) == SwapchainRotation::Rotate90);
  assert(VkTransformToRotation(0x4) == SwapchainRotation::Rotate180);
  assert(VkTransformToRotation(0x8) == SwapchainRotation::Rotate270);

  auto e0 = LogicalToPhysicalExtent(2712, 1220, SwapchainRotation::Identity);
  assert(e0.width == 2712 && e0.height == 1220);
  auto e90 = LogicalToPhysicalExtent(2712, 1220, SwapchainRotation::Rotate90);
  assert(e90.width == 1220 && e90.height == 2712);
  auto e180 = LogicalToPhysicalExtent(2712, 1220, SwapchainRotation::Rotate180);
  assert(e180.width == 2712 && e180.height == 1220);
  auto e270 = LogicalToPhysicalExtent(2712, 1220, SwapchainRotation::Rotate270);
  assert(e270.width == 1220 && e270.height == 2712);
}

static void TestRectsAndViewports() {
  const int32_t lw = 2712, lh = 1220;
  auto r0 = RotateRect(10, 20, 310, 220, lw, lh, SwapchainRotation::Identity);
  assert(r0.left == 10 && r0.top == 20 && r0.right == 310 && r0.bottom == 220);

  auto r90 = RotateRect(0, 0, 100, 50, lw, lh, SwapchainRotation::Rotate90);
  assert(r90.left == 1170 && r90.top == 0 && r90.right == 1220 && r90.bottom == 100);

  auto r180 = RotateRect(0, 0, 100, 50, lw, lh, SwapchainRotation::Rotate180);
  assert(r180.left == 2612 && r180.top == 1170 && r180.right == 2712 && r180.bottom == 1220);

  auto r270 = RotateRect(0, 0, 100, 50, lw, lh, SwapchainRotation::Rotate270);
  assert(r270.left == 0 && r270.top == 2612 && r270.right == 50 && r270.bottom == 2712);

  auto v90 = RotateViewport(0.0f, 0.0f, 2712.0f, 1220.0f, 2712.0f, 1220.0f, SwapchainRotation::Rotate90);
  assert(Near(v90.x, 0.0f) && Near(v90.y, 0.0f) && Near(v90.width, 1220.0f) && Near(v90.height, 2712.0f));
}

static void TestOrthoMatchesRotateNdc() {
  const float cw = 2712.0f, ch = 1220.0f;
  const float pts[4][2] = {{0.0f, 0.0f}, {cw, 0.0f}, {0.0f, ch}, {cw, ch}};
  const SwapchainRotation rots[4] = {
      SwapchainRotation::Identity, SwapchainRotation::Rotate90,
      SwapchainRotation::Rotate180, SwapchainRotation::Rotate270};
  for (SwapchainRotation rot : rots) {
    float row0[2], row1[2], t[2];
    BuildImGuiOrthoRotated(cw, ch, rot, row0, row1, t);
    for (const auto &p : pts) {
      const float base_x = p[0] * (2.0f / cw) - 1.0f;
      const float base_y = p[1] * (-2.0f / ch) + 1.0f;
      const RotatedVec2 exp = RotateNdcHlsl(base_x, base_y, rot);
      const float got_x = row0[0] * p[0] + row0[1] * p[1] + t[0];
      const float got_y = row1[0] * p[0] + row1[1] * p[1] + t[1];
      assert(Near(got_x, exp.x) && Near(got_y, exp.y));
    }
  }
}

int main() {
  TestMappings();
  TestRectsAndViewports();
  TestOrthoMatchesRotateNdc();
  std::puts("swapchain_rotation_test: PASS");
  return 0;
}
