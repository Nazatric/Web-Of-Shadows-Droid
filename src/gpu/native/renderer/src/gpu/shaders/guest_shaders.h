// gpu/shaders/guest_shaders.h
// Copyright Rien Gupta <rgupta9@scu.edu>
// BSD 3-Clause

#pragma once

#include <vector>

#include <rex/types.h>

#include <plume_render_interface.h>

#include "gpu/resources.h"

struct ShaderCacheEntry;

namespace eot::gpu {

struct VideoState;

constexpr u32 kSpecR11G11B10Normal = 1u << 0;
constexpr u32 kSpecAlphaTest = 1u << 1;
constexpr u32 kSpecSintTexcoord = 1u << 2;

bool GuestShadersInit();
u32 GuestShaderCacheCount();

GuestShader *RegisterGuestShader(VideoState &s, u32 object_va, bool is_pixel);
GuestShader *FindGuestShader(VideoState &s, u32 object_va);
void DrainShaderGraveyardLocked(VideoState &s);

const ShaderCacheEntry *FindShaderCacheEntry(u64 hash);
u64 CanonicalShaderHash(u64 hash);
void VertexInputsFromEntry(const ShaderCacheEntry &e, std::vector<VertexInput> &out);
// WoS port (fix56): the shader's inputs with what its (D3D-patched) vfetches read right now:
// 1 all decoded, 0 none/undecodable (name binding), -1 not patched yet
int LiveFetchInputs(const GuestShader &vs, std::vector<VertexInput> &out);
enum class VsVariant : u8 { Trimmed = 0, Full = 1, PositionOnly = 2, Velocity = 3 };
VsVariant VsVariantFor(const ShaderCacheEntry *vs, const ShaderCacheEntry *ps, bool null_ps,
                       bool velocity = false);
bool EntryHasVelocity(const ShaderCacheEntry *e);

plume::RenderShader *GetHostShaderByHash(VideoState &s, u64 hash, u32 spec_mask, bool is_pixel,
                                         bool worker = false,
                                         VsVariant variant = VsVariant::Trimmed);

// WoS port: on stock Adreno GLNext drivers the guest SPIR-V modules are baked per
// specialization value and rewritten from PhysicalStorageBuffer64/Int64 to 3 read-only dynamic
// SSBO bindings (set 1, bindings 0..2), so pipeline creation must not also pass
// VkSpecializationInfo or push buffer device addresses. Mali and custom drivers (Turnip/PurpleVK)
// keep VkSpecializationInfo and PSB64.
bool HostShaderSpecConstantsBaked(VideoState &s);

// WoS port: rewrite image/sampler OpTypeRuntimeArray declarations to fixed-size OpTypeArray
// and strip descriptor-indexing capabilities/extensions/NonUniform decorations for drivers with
// descriptorIndexing == false (e.g. Adreno 618 Vulkan 1.1). Returns false if malformed.
bool PatchSpirvNonBindless(std::vector<u8> &spirv, u32 tex_count, u32 cube_count,
                           u32 sampler_count);

// WoS port: guard every GLSL.std.450 Log2(x) call with FMax(x, 1.17549435e-38f) and strip
// RelaxedPrecision on its result so Log2(0.0) cannot produce undefined fog/pow values on mobile
// GPUs (observed on Mali-G720 distant tree fog ps=6d386adebe7b698a where ps_c1.y = -0.014).
bool GuardSpirvLog2(std::vector<u8> &spirv);

// Exposed for standalone spirv-val verification across all 1,161 guest shaders.
bool BakeSpirvForStockAdreno(std::vector<u8> &spirv, u32 spec_value, bool bindless_supported,
                             u32 tex_count, u32 cube_count, u32 sampler_count);

plume::RenderShader *ResolveHostShader(VideoState &s, GuestShader &shader, u32 spec_mask,
                                       VsVariant variant = VsVariant::Trimmed);

// Fast 2-fetch, 1-block replacement for the full-screen tonemap shader ps=539fc9f00bfb0b9c
// (drops proven-dead t2 fetch and 27 dead PWL gamma branches when biased==0, sint==0,
// (packedDec3 & 0xC0000000)==0x40000000, and !(spec & kSpecAlphaTest)).
constexpr u64 kFastTonemap539fc9f0Hash = 0x539fc9f00bfb0b9cull;
constexpr u64 kFastTonemap539fc9f0PsoHash = 0x539fc9f00bfb0b9dull;
plume::RenderShader *ResolveFastTonemap539fc9f0Shader(VideoState &s);

// Universal pixel-shader fast path: folds runtime loads of biasedTextures (+392),
// sintTexcoords (+388), and packedDec3 sRGB-encode bit 31 (+396 & 0x80000000) to 0 and drops
// all dead PWL gamma decode/encode & bias branches, zero-wins FMul selects/CFG diamonds,
// redundant NMax/NMin(load, load), manual QuerySizeLod+FDiv texture offsets, and 6-branch Xenos
// software cube-map forward/inverse face-selection (716/716 PS, -60.3% bytes vs orig, -91.2%
// branches, -99.97% OpPhi, -79.9% QuerySizeLod, -58.1% FDiv, 2,148/2,148 spirv-val PASS).
constexpr u64 kSlimUnbiasedPsSalt = 0x534c494d5f505331ull;
constexpr u64 kSlimNoAlphaTestPsSalt = 0x534c494d5f4e4f41ull;
bool StripDeadBiasSintSrgb(std::vector<u8> &spirv);
// Removes dead `if ((SpecId0 & kSpecAlphaTest) != 0) { ... OpKill; }` blocks when
// `(spec & kSpecAlphaTest) == 0`, restoring Early-Z/FPK on Mali & HSR/LRZ on Adreno.
bool StripDeadAlphaTestSpec(std::vector<u8> &spirv);
plume::RenderShader *GetSlimPixelShaderByHash(VideoState &s, u64 hash, u32 spec_mask,
                                              bool worker = false, bool strip_alpha_test = false);
plume::RenderShader *ResolveSlimPixelShader(VideoState &s, GuestShader &shader, u32 spec_mask,
                                            bool strip_alpha_test = false);

struct ShaderPrewarmStats {
  bool active = false;
  bool finished = false;
  bool cache_warm = false;
  u32 done = 0;
  u32 total = 0;
  u32 shaders_done = 0;
  u32 shaders_total = 0;
  u32 pipelines_done = 0;
  u32 pipelines_total = 0;
};

// Compiles every embedded guest shader variant (plus fast tonemap & dynamic-SSBO specs) on a
// low-priority background thread so the game boots straight into the menu without stalling.
void GuestShadersStartPrewarm(VideoState &s);
void GuestShadersStopPrewarm();
ShaderPrewarmStats GuestShadersGetPrewarmStats();

}
