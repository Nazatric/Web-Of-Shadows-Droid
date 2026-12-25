// gpu/vertex_layout.h
// Copyright Rien Gupta <rgupta9@scu.edu>
// BSD 3-Clause

#pragma once

#include <vector>

#include <rex/types.h>

#include <plume_render_interface.h>

#include "gpu/d3d.h"
#include "gpu/resources.h"
#include "gpu/shaders/guest_shaders.h"

namespace eot::gpu {

struct VideoState;

constexpr u32 kSpecLayoutBits = kSpecR11G11B10Normal | kSpecSintTexcoord;

void CanonicalizeDeclElements(DeclElement *elements, u32 count);

constexpr u32 kSyntheticVertexSlot = 15;

struct InputLayout {
  u64 key = 0;
  std::vector<plume::RenderInputElement> elements;
  u32 streamMask = 0;
  bool needsSyntheticSlot = false;
  u32 swappedTexcoords = 0;
  u32 swappedNormals = 0;
  u32 swappedBinormals = 0;
  u32 swappedTangents = 0;
  u32 swappedBlendWeights = 0;
  u32 swappedPositions = 0;
  u32 sintTexcoords = 0;
  u32 packedDec3 = 0;
  bool anyPacked111110 = false;
  u32 spec = 0;
  u32 streamExtent[16] = {};
  u32 morphStreams = 0;
  bool fetchBound = false; // WoS port (fix56): inputs bound by the shader's vfetches
  std::vector<u8> declRaw;
};

const InputLayout *GetInputLayout(VideoState &s, GuestShader &vs, u32 declaration_va);

const InputLayout *GetInputLayoutFromRaw(u64 vs_hash, const std::vector<VertexInput> &inputs,
                                         const u8 *decl_raw, u32 decl_count);

// WoS port: fallback for Vulkan drivers lacking optional *_USCALED / *_SSCALED vertex formats
// (e.g. stock Adreno 710 reports scaledVertexFormatMask=0x0). When all 12 bits are set
// (Mali/Turnip), ScaledElementNeedsFallback() is never triggered and zero extra work occurs.
inline int ScaledFormatBit(plume::RenderFormat f) {
  switch (f) {
  case plume::RenderFormat::R8G8B8A8_UINT: return 0;
  case plume::RenderFormat::R8G8B8A8_SINT: return 1;
  case plume::RenderFormat::R8G8_UINT: return 2;
  case plume::RenderFormat::R8G8_SINT: return 3;
  case plume::RenderFormat::R8_UINT: return 4;
  case plume::RenderFormat::R8_SINT: return 5;
  case plume::RenderFormat::R16G16B16A16_UINT: return 6;
  case plume::RenderFormat::R16G16B16A16_SINT: return 7;
  case plume::RenderFormat::R16G16_UINT: return 8;
  case plume::RenderFormat::R16G16_SINT: return 9;
  case plume::RenderFormat::R16_UINT: return 10;
  case plume::RenderFormat::R16_SINT: return 11;
  default: return -1;
  }
}

inline bool ScaledElementNeedsFallback(const plume::RenderInputElement &e, u32 scaled_mask) {
  if (scaled_mask == 0xFFFu || (e.semanticIndex & 0x100u) == 0u)
    return false;
  const int bit = ScaledFormatBit(e.format);
  return bit >= 0 && (scaled_mask & (1u << bit)) == 0u;
}

inline plume::RenderFormat ScaledFallbackFloatFormat(plume::RenderFormat f, u32 *out_lanes = nullptr) {
  u32 lanes = 0;
  plume::RenderFormat out = f;
  switch (f) {
  case plume::RenderFormat::R8_UINT:
  case plume::RenderFormat::R8_SINT:
  case plume::RenderFormat::R16_UINT:
  case plume::RenderFormat::R16_SINT:
    lanes = 1; out = plume::RenderFormat::R32_FLOAT; break;
  case plume::RenderFormat::R8G8_UINT:
  case plume::RenderFormat::R8G8_SINT:
  case plume::RenderFormat::R16G16_UINT:
  case plume::RenderFormat::R16G16_SINT:
    lanes = 2; out = plume::RenderFormat::R32G32_FLOAT; break;
  case plume::RenderFormat::R8G8B8A8_UINT:
  case plume::RenderFormat::R8G8B8A8_SINT:
  case plume::RenderFormat::R16G16B16A16_UINT:
  case plume::RenderFormat::R16G16B16A16_SINT:
    lanes = 4; out = plume::RenderFormat::R32G32B32A32_FLOAT; break;
  default:
    break;
  }
  if (out_lanes)
    *out_lanes = lanes;
  return out;
}

struct ScaledStreamPlan {
  u32 fallbackMask = 0;
  u32 origStride[16] = {};
  u32 expandedStride[16] = {};
  // For each element index in layout.elements: UINT32_MAX if untouched, else destination offset.
  std::vector<u32> dstOffsets;
};

inline bool BuildScaledFallbackPlan(const InputLayout &layout, const u32 strides[16],
                                    u32 scaled_mask, ScaledStreamPlan *out) {
  if (scaled_mask == 0xFFFu)
    return false;
  bool any = false;
  for (const auto &e : layout.elements) {
    if (ScaledElementNeedsFallback(e, scaled_mask)) {
      any = true;
      break;
    }
  }
  if (!any)
    return false;
  out->fallbackMask = 0;
  out->dstOffsets.assign(layout.elements.size(), ~0u);
  for (u32 S = 0; S < 16; ++S) {
    out->origStride[S] = strides[S];
    out->expandedStride[S] = (strides[S] + 3u) & ~3u;
  }
  for (size_t i = 0; i < layout.elements.size(); ++i) {
    const auto &e = layout.elements[i];
    if (!ScaledElementNeedsFallback(e, scaled_mask) || e.slotIndex >= 16)
      continue;
    u32 lanes = 0;
    ScaledFallbackFloatFormat(e.format, &lanes);
    if (!lanes)
      continue;
    const u32 S = e.slotIndex;
    out->fallbackMask |= (1u << S);
    out->dstOffsets[i] = out->expandedStride[S];
    out->expandedStride[S] += lanes * 4u;
  }
  return out->fallbackMask != 0;
}

}
