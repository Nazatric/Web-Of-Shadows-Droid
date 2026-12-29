// gpu/swapchain_rotation.h
// Pure math helpers for Android Vulkan swapchain pre-rotation (preTransform == currentTransform).
// Eliminates SurfaceFlinger's per-frame full-screen GPU rotation pass on Mali & Adreno panels.
#pragma once

#include <algorithm>
#include <cstdint>

namespace eot::gpu {

enum class SwapchainRotation : uint32_t {
  Identity = 0,
  Rotate90 = 1,
  Rotate180 = 2,
  Rotate270 = 3,
};

struct RotatedExtent {
  uint32_t width = 0;
  uint32_t height = 0;
};

struct RotatedRect {
  int32_t left = 0;
  int32_t top = 0;
  int32_t right = 0;
  int32_t bottom = 0;
};

struct RotatedViewport {
  float x = 0.0f;
  float y = 0.0f;
  float width = 0.0f;
  float height = 0.0f;
};

struct RotatedVec2 {
  float x = 0.0f;
  float y = 0.0f;
};

constexpr SwapchainRotation VkTransformToRotation(uint32_t vk_transform) noexcept {
  // Matches VkSurfaceTransformFlagBitsKHR values from vulkan_core.h.
  switch (vk_transform) {
    case 0x00000002u:  // VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR
      return SwapchainRotation::Rotate90;
    case 0x00000004u:  // VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR
      return SwapchainRotation::Rotate180;
    case 0x00000008u:  // VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR
      return SwapchainRotation::Rotate270;
    default:
      return SwapchainRotation::Identity;
  }
}

constexpr RotatedExtent LogicalToPhysicalExtent(uint32_t lw, uint32_t lh,
                                                SwapchainRotation rot) noexcept {
  if (rot == SwapchainRotation::Rotate90 || rot == SwapchainRotation::Rotate270) {
    return {lh, lw};
  }
  return {lw, lh};
}

// Rotates a pixel rect in logical [0..lw] x [0..lh] space into physical swapchain pixel space.
// Vulkan NDC: x_ndc' = -y_ndc, y_ndc' = x_ndc for ROTATE_90 (px = lh - ly, py = lx).
inline RotatedRect RotateRect(int32_t left, int32_t top, int32_t right, int32_t bottom,
                              int32_t lw, int32_t lh, SwapchainRotation rot) noexcept {
  switch (rot) {
    case SwapchainRotation::Rotate90:
      return {lh - bottom, left, lh - top, right};
    case SwapchainRotation::Rotate180:
      return {lw - right, lh - bottom, lw - left, lh - top};
    case SwapchainRotation::Rotate270:
      return {top, lw - right, bottom, lw - left};
    case SwapchainRotation::Identity:
    default:
      return {left, top, right, bottom};
  }
}

inline RotatedViewport RotateViewport(float x, float y, float w, float h,
                                      float lw, float lh, SwapchainRotation rot) noexcept {
  switch (rot) {
    case SwapchainRotation::Rotate90:
      return {lh - (y + h), x, h, w};
    case SwapchainRotation::Rotate180:
      return {lw - (x + w), lh - (y + h), w, h};
    case SwapchainRotation::Rotate270:
      return {y, lw - (x + w), h, w};
    case SwapchainRotation::Identity:
    default:
      return {x, y, w, h};
  }
}

// Rotates HLSL clip-space XY (prior to dxc's -fvk-invert-y flip, so y_vk = -y_hlsl).
constexpr RotatedVec2 RotateNdcHlsl(float x, float y, SwapchainRotation rot) noexcept {
  switch (rot) {
    case SwapchainRotation::Rotate90:
      return {y, -x};
    case SwapchainRotation::Rotate180:
      return {-x, -y};
    case SwapchainRotation::Rotate270:
      return {-y, x};
    case SwapchainRotation::Identity:
    default:
      return {x, y};
  }
}

// Builds a 2x2 row-major matrix + translation mapping ImGui logical coordinates [0..cw] x [0..ch]
// straight into rotated HLSL clip space (prior to -fvk-invert-y).
inline void BuildImGuiOrthoRotated(float cw, float ch, SwapchainRotation rot,
                                   float row0[2], float row1[2], float translate[2]) noexcept {
  const float sx = cw > 0.0f ? 2.0f / cw : 0.0f;
  const float sy = ch > 0.0f ? -2.0f / ch : 0.0f;
  switch (rot) {
    case SwapchainRotation::Rotate90:
      row0[0] = 0.0f;
      row0[1] = sy;
      row1[0] = -sx;
      row1[1] = 0.0f;
      translate[0] = 1.0f;
      translate[1] = 1.0f;
      break;
    case SwapchainRotation::Rotate180:
      row0[0] = -sx;
      row0[1] = 0.0f;
      row1[0] = 0.0f;
      row1[1] = -sy;
      translate[0] = 1.0f;
      translate[1] = -1.0f;
      break;
    case SwapchainRotation::Rotate270:
      row0[0] = 0.0f;
      row0[1] = -sy;
      row1[0] = sx;
      row1[1] = 0.0f;
      translate[0] = -1.0f;
      translate[1] = -1.0f;
      break;
    case SwapchainRotation::Identity:
    default:
      row0[0] = sx;
      row0[1] = 0.0f;
      row1[0] = 0.0f;
      row1[1] = sy;
      translate[0] = -1.0f;
      translate[1] = 1.0f;
      break;
  }
}

}  // namespace eot::gpu
