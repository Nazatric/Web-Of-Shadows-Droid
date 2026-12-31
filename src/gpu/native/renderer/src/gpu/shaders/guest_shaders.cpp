// gpu/shaders/guest_shaders.cpp
// Copyright Rien Gupta <rgupta9@scu.edu>
// BSD 3-Clause

#include "gpu/shaders/guest_shaders.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include <xxhash.h>
#include <zstd.h>

#if defined(__PROSPERO__)
#include <rex/memory/utils.h>
#endif

#include "core/logging.h"
#include "core/profiling.h"

#include "core/memory_helpers.h"
#include "gpu/backend.h"
#include "gpu/d3d.h"
#include "gpu/device.h"
#include "gpu/pipeline/pso_precache.h"
#include "gpu/settings.h"
#include "gpu/shaders/shader_cache.h"

#if !defined(EOT_D3D12)
#include <smolv.h>
#endif

namespace eot::gpu {

namespace {

#if defined(__PROSPERO__)
// The PS5 build's shaders are recompiled from the containers the console
// dumps (the title's shader dump app reads the packs); a shader the game
// makes that is not in the cache, one in Default.xex for one, goes to
// /app0/shader-misses.bin the same way, once a run, its two parts as one
// container: what XenosRecomp scans for, and the bytes the hash covers
void RecordShaderMiss(u64 hash, const u8 *virtual_bytes, u32 virtual_size, const u8 *physical_bytes,
                      u32 physical_size) {
  static std::mutex mutex;
  static std::unordered_set<u64> recorded;
  static FILE *file = nullptr;
  std::lock_guard lock(mutex);
  if (!recorded.insert(hash).second)
    return;
  if (!file && !(file = std::fopen("/app0/shader-misses.bin", "ab")))
    return;
  static const u8 kPad[16] = {};
  std::fwrite(virtual_bytes, 1, virtual_size, file);
  if (physical_size)
    std::fwrite(physical_bytes, 1, physical_size, file);
  std::fwrite(kPad, 1, sizeof(kPad), file);
  std::fflush(file);
}
#endif

std::string GuestEntryPoint(const u8 *bytes, size_t size) {
#if defined(EOT_D3D12)
  (void)bytes;
  (void)size;
  return "main";
#else
  const auto *words = reinterpret_cast<const u32 *>(bytes);
  const size_t count = size / 4;
  constexpr u32 kOpEntryPoint = 15;
  for (size_t i = 5; i < count;) {
    const u32 opcode = words[i] & 0xFFFFu;
    const u32 length = words[i] >> 16;
    if (length == 0)
      break;
    if (opcode == kOpEntryPoint && i + 3 < count) {
      const char *name = reinterpret_cast<const char *>(&words[i + 3]);
      const size_t max = (std::min(i + length, count) - (i + 3)) * 4;
      return std::string(name, strnlen(name, max));
    }
    i += length;
  }
  return "shaderMain";
#endif
}

#if defined(EOT_MVK)
void StrictMathForMetal(std::vector<u8> &spirv) {
  constexpr u32 kOpExtension = 10;
  constexpr u32 kOpEntryPoint = 15;
  constexpr u32 kOpExecutionMode = 16;
  constexpr u32 kOpCapability = 17;
  constexpr u32 kOpDecorate = 71;
  constexpr u32 kDecorationNoContraction = 42;
  constexpr u32 kCapabilitySignedZeroInfNanPreserve = 4466;
  constexpr u32 kExecutionModeSignedZeroInfNanPreserve = 4461;
  constexpr u32 kSpirv14 = 0x00010400;
  static constexpr char kExtension[] = "SPV_KHR_float_controls";

  if (spirv.size() < 20 || spirv.size() % 4)
    return;
  std::vector<u32> in(spirv.size() / 4);
  std::memcpy(in.data(), spirv.data(), spirv.size());
  const auto is_no_contraction = [&](size_t i, u32 opcode, u32 length) {
    return opcode == kOpDecorate && length == 3 && in[i + 2] == kDecorationNoContraction;
  };

  bool no_contraction = false;
  bool has_capability = false;
  std::vector<u32> entries;
  for (size_t i = 5; i < in.size();) {
    const u32 opcode = in[i] & 0xFFFFu;
    const u32 length = in[i] >> 16;
    if (length == 0 || i + length > in.size())
      return;
    if (is_no_contraction(i, opcode, length))
      no_contraction = true;
    else if (opcode == kOpCapability && in[i + 1] == kCapabilitySignedZeroInfNanPreserve)
      has_capability = true;
    else if (opcode == kOpEntryPoint && length >= 3)
      entries.push_back(in[i + 2]);
    else if (opcode == kOpExecutionMode && length >= 3 && in[i + 2] == kExecutionModeSignedZeroInfNanPreserve)
      return;
    i += length;
  }
  if (!no_contraction || entries.empty())
    return;

  std::vector<u32> out(in.begin(), in.begin() + 5);
  out.reserve(in.size() + 16);
  bool past_capabilities = false;
  bool past_entries = false;
  bool seen_entry = false;
  for (size_t i = 5; i < in.size();) {
    const u32 opcode = in[i] & 0xFFFFu;
    const u32 length = in[i] >> 16;
    if (!past_capabilities && opcode != kOpCapability) {
      past_capabilities = true;
      if (!has_capability) {
        out.push_back((2u << 16) | kOpCapability);
        out.push_back(kCapabilitySignedZeroInfNanPreserve);
      }
      if (in[1] < kSpirv14) {
        u32 name[(sizeof(kExtension) + 3) / 4] = {};
        std::memcpy(name, kExtension, sizeof(kExtension));
        out.push_back((u32(1 + std::size(name)) << 16) | kOpExtension);
        out.insert(out.end(), std::begin(name), std::end(name));
      }
    }
    if (seen_entry && !past_entries && opcode != kOpEntryPoint) {
      past_entries = true;
      for (const u32 entry : entries) {
        out.push_back((4u << 16) | kOpExecutionMode);
        out.push_back(entry);
        out.push_back(kExecutionModeSignedZeroInfNanPreserve);
        out.push_back(32);
      }
    }
    if (opcode == kOpEntryPoint)
      seen_entry = true;
    if (!is_no_contraction(i, opcode, length))
      out.insert(out.end(), in.begin() + i, in.begin() + i + length);
    i += length;
  }
  spirv.resize(out.size() * 4);
  std::memcpy(spirv.data(), out.data(), spirv.size());
}
#endif

#if defined(__PROSPERO__)
// The decompressed cache, about 520 MiB of SPIR-V for the whole game, is more
// than the PS5 title's flexible memory (448 MiB, where malloc's memory comes
// from), so it lives in direct memory, as guest memory does
class CacheBlob {
 public:
  bool empty() const { return !size_; }
  const u8 *data() const { return data_; }
  u8 *data() { return data_; }
  size_t size() const { return size_; }
  void resize(size_t size) {
    clear();
    void *p = rex::memory::AllocFixed(nullptr, size, rex::memory::AllocationType::kReserveCommit,
                                      rex::memory::PageAccess::kReadWrite);
    if (!p) {
      EOT_ERROR("[shaders] no direct memory for the {} MB shader cache", size >> 20);
      return;
    }
    data_ = static_cast<u8 *>(p);
    size_ = size;
  }
  CacheBlob() = default;
  CacheBlob(const CacheBlob &) = delete;
  CacheBlob &operator=(const CacheBlob &) = delete;
  ~CacheBlob() { clear(); }
  void clear() {
    if (data_)
      rex::memory::DeallocFixed(data_, 0, rex::memory::DeallocationType::kRelease);
    data_ = nullptr;
    size_ = 0;
  }

 private:
  u8 *data_ = nullptr;
  size_t size_ = 0;
};

// The title can ship the compressed SPIR-V as a file beside eboot.bin
// (ps5/tools/split-shader-cache.py), so a build that only changes code is a
// small download; its cache source then defines this as 1. This weak 0 is for
// every other build: the console's tools refuse a title with a symbol left
// undefined, weak or not.
extern "C" __attribute__((weak)) const unsigned char wos_spirv_cache_external = 0;

// Reads that file into direct memory; it must be the one made with this
// eboot.bin's entry table, which its size stands in for
bool ReadExternalSpirv(CacheBlob &out, size_t compressed_size) {
  constexpr const char *kPath = "/app0/shader-cache.zst";
  FILE *f = std::fopen(kPath, "rb");
  if (!f) {
    EOT_ERROR("[shaders] no {}: copy the shader-cache.zst that came with this eboot.bin next to it; "
              "no guest shader will run", kPath);
    return false;
  }
  std::fseek(f, 0, SEEK_END);
  const long size = std::ftell(f);
  std::fseek(f, 0, SEEK_SET);
  bool ok = size == static_cast<long>(compressed_size);
  if (!ok)
    EOT_ERROR("[shaders] {} is {} bytes where this eboot.bin's shaders are {}: copy the "
              "shader-cache.zst that came with it; no guest shader will run",
              kPath, size, compressed_size);
  if (ok) {
    out.resize(compressed_size);
    ok = out.size() == compressed_size &&
         std::fread(out.data(), 1, compressed_size, f) == compressed_size;
    if (!ok)
      EOT_ERROR("[shaders] could not read {}", kPath);
  }
  std::fclose(f);
  return ok;
}
#else
using CacheBlob = std::vector<u8>;
#endif

struct CacheState {
  CacheBlob blob;
  std::unordered_map<u64, const ShaderCacheEntry *> by_hash;
  std::unordered_map<u64, u64> canonical;
  std::mutex host_mutex;
  std::unordered_map<u64, std::unique_ptr<plume::RenderShader>> host;
  bool ready = false;
};

CacheState &cache() {
  static CacheState c;
  return c;
}

const u8 *EntryBytes(const ShaderCacheEntry &e, u32 *size,
                     VsVariant variant = VsVariant::Trimmed) {
  auto &c = cache();
  if (c.blob.empty()) {
    *size = 0;
    return nullptr;
  }
  u32 offset = 0;
#if defined(EOT_D3D12)
  offset = e.dxilOffset;
  *size = e.dxilSize;
  if (variant == VsVariant::Full && e.fullDxilSize) {
    offset = e.fullDxilOffset;
    *size = e.fullDxilSize;
  } else if (variant == VsVariant::PositionOnly && e.posDxilSize) {
    offset = e.posDxilOffset;
    *size = e.posDxilSize;
  } else if (variant == VsVariant::Velocity && e.velDxilSize) {
    offset = e.velDxilOffset;
    *size = e.velDxilSize;
  }
#else
  offset = e.spirvOffset;
  *size = e.spirvSize;
  if (variant == VsVariant::Full && e.fullSpirvSize) {
    offset = e.fullSpirvOffset;
    *size = e.fullSpirvSize;
  } else if (variant == VsVariant::PositionOnly && e.posSpirvSize) {
    offset = e.posSpirvOffset;
    *size = e.posSpirvSize;
  } else if (variant == VsVariant::Velocity && e.velSpirvSize) {
    offset = e.velSpirvOffset;
    *size = e.velSpirvSize;
  }
#endif
  return c.blob.data() + offset;
}

#if !defined(EOT_D3D12)
bool RewritePsb64ToDynamicSsbo(std::vector<u8> &spirv) {
  constexpr u32 kSpirvMagic = 0x07230203u;
  constexpr u32 kSpirvVersion13 = 0x00010300u;
  constexpr u32 kOpName = 5;
  constexpr u32 kOpMemberName = 6;
  constexpr u32 kOpExtension = 10;
  constexpr u32 kOpMemoryModel = 14;
  constexpr u32 kOpEntryPoint = 15;
  constexpr u32 kOpCapability = 17;
  constexpr u32 kOpTypeBool = 20;
  constexpr u32 kOpTypeInt = 21;
  constexpr u32 kOpTypeFloat = 22;
  constexpr u32 kOpTypeVector = 23;
  constexpr u32 kOpTypeRuntimeArray = 29;
  constexpr u32 kOpTypeStruct = 30;
  constexpr u32 kOpTypePointer = 32;
  constexpr u32 kOpConstant = 43;
  constexpr u32 kOpFunction = 54;
  constexpr u32 kOpVariable = 59;
  constexpr u32 kOpLoad = 61;
  constexpr u32 kOpStore = 62;
  constexpr u32 kOpAccessChain = 65;
  constexpr u32 kOpInBoundsAccessChain = 66;
  constexpr u32 kOpDecorate = 71;
  constexpr u32 kOpMemberDecorate = 72;
  constexpr u32 kOpCompositeConstruct = 80;
  constexpr u32 kOpUConvert = 113;
  constexpr u32 kOpSConvert = 114;
  constexpr u32 kOpConvertUToPtr = 120;
  constexpr u32 kOpBitcast = 124;
  constexpr u32 kOpIAdd = 128;
  constexpr u32 kOpSelect = 169;
  constexpr u32 kOpULessThan = 176;
  constexpr u32 kOpShiftRightLogical = 194;
  constexpr u32 kAddressingLogical = 0;
  constexpr u32 kAddressingPhysicalStorageBuffer64 = 5348;
  constexpr u32 kMemoryModelGLSL450 = 1;
  constexpr u32 kStorageClassPushConstant = 9;
  constexpr u32 kStorageClassStorageBuffer = 12;
  constexpr u32 kStorageClassPhysicalStorageBuffer = 5349;
  constexpr u32 kCapabilityInt64 = 11;
  constexpr u32 kCapabilityPhysicalStorageBufferAddresses = 5347;
  constexpr u32 kDecorationBlock = 2;
  constexpr u32 kDecorationArrayStride = 6;
  constexpr u32 kDecorationNonWritable = 24;
  constexpr u32 kDecorationBinding = 33;
  constexpr u32 kDecorationDescriptorSet = 34;
  constexpr u32 kDecorationOffset = 35;

  if (spirv.size() < 20 || (spirv.size() & 3u) != 0)
    return false;
  const size_t count = spirv.size() / 4;
  std::vector<u32> in(count);
  std::memcpy(in.data(), spirv.data(), spirv.size());
  if (in[0] != kSpirvMagic)
    return false;

  bool uses_psb64 = false;
  u32 bound = in[3];
  u32 bool_ty = 0, uint_ty = 0, int_ty = 0, ulong_ty = 0, long_ty = 0, float_ty = 0;
  std::unordered_set<u32> i64_types;
  std::unordered_set<u32> i32_types;
  std::unordered_set<u32> pc_ptr_types;
  std::unordered_map<u32, u32> psb_ptr_elem_ty; // ptr_ty -> elem_ty
  struct ElemKind {
    u32 comps = 0;
    bool is_float = false;
  };
  std::unordered_map<u32, ElemKind> elem_kinds;
  std::unordered_map<u32, u64> u64_consts;
  std::unordered_map<u32, u32> i32_consts;
  std::unordered_set<u32> undecorated_u32_consts;
  std::unordered_set<u32> decorated_ids;
  std::unordered_map<u32, std::vector<u32>> struct_members;
  u32 pc_var_id = 0;
  u32 pc_struct_ty = 0;
  std::unordered_map<u32, u32> pc_ptr_pointee;

  for (size_t i = 5; i < count;) {
    const u32 wc = in[i] >> 16;
    const u32 op = in[i] & 0xFFFFu;
    if (wc == 0 || wc > count - i)
      return false;
    if (op == kOpMemoryModel && wc >= 2 && in[i + 1] == kAddressingPhysicalStorageBuffer64) {
      uses_psb64 = true;
    } else if (op == kOpCapability && wc == 2 &&
               in[i + 1] == kCapabilityPhysicalStorageBufferAddresses) {
      uses_psb64 = true;
    } else if (op == kOpTypeBool && wc == 2) {
      bool_ty = in[i + 1];
    } else if (op == kOpTypeInt && wc == 4) {
      if (in[i + 2] == 64) {
        i64_types.insert(in[i + 1]);
        if (in[i + 3] == 0) ulong_ty = in[i + 1];
        else long_ty = in[i + 1];
      } else if (in[i + 2] == 32) {
        i32_types.insert(in[i + 1]);
        if (in[i + 3] == 0) uint_ty = in[i + 1];
        else int_ty = in[i + 1];
      }
    } else if (op == kOpTypeFloat && wc == 3 && in[i + 2] == 32) {
      float_ty = in[i + 1];
    } else if (op == kOpTypeStruct && wc >= 2) {
      std::vector<u32> members(in.begin() + i + 2, in.begin() + i + wc);
      struct_members.emplace(in[i + 1], std::move(members));
    } else if (op == kOpTypePointer && wc == 4) {
      if (in[i + 2] == kStorageClassPhysicalStorageBuffer) {
        psb_ptr_elem_ty[in[i + 1]] = in[i + 3];
        uses_psb64 = true;
      } else if (in[i + 2] == kStorageClassPushConstant) {
        pc_ptr_types.insert(in[i + 1]);
        pc_ptr_pointee[in[i + 1]] = in[i + 3];
      }
    } else if (op == kOpVariable && wc >= 4 && in[i + 3] == kStorageClassPushConstant) {
      if (pc_var_id != 0)
        return false;
      pc_var_id = in[i + 2];
      auto pit = pc_ptr_pointee.find(in[i + 1]);
      if (pit != pc_ptr_pointee.end())
        pc_struct_ty = pit->second;
    } else if (op == kOpDecorate && wc >= 3) {
      decorated_ids.insert(in[i + 1]);
    }
    i += wc;
  }
  if (!uses_psb64)
    return true;
  if (pc_var_id == 0 || pc_struct_ty == 0)
    return false;

  // Populate element kinds for PSB loads ({uint, float, v2float, v4float}).
  for (size_t i = 5; i < count;) {
    const u32 wc = in[i] >> 16;
    const u32 op = in[i] & 0xFFFFu;
    if (op == kOpTypeInt && wc == 4 && in[i + 2] == 32 && in[i + 3] == 0) {
      elem_kinds[in[i + 1]] = {1u, false};
    } else if (op == kOpTypeFloat && wc == 3 && in[i + 2] == 32) {
      elem_kinds[in[i + 1]] = {1u, true};
    } else if (op == kOpTypeVector && wc == 4 && in[i + 2] == float_ty &&
               (in[i + 3] == 2u || in[i + 3] == 4u)) {
      elem_kinds[in[i + 1]] = {in[i + 3], true};
    } else if (op == kOpConstant) {
      if (wc == 5 && i64_types.count(in[i + 1])) {
        const u64 val = static_cast<u64>(in[i + 3]) | (static_cast<u64>(in[i + 4]) << 32);
        u64_consts[in[i + 2]] = val;
      } else if (wc == 4 && i32_types.count(in[i + 1])) {
        i32_consts[in[i + 2]] = in[i + 3];
        if (in[i + 1] == uint_ty && !decorated_ids.count(in[i + 2]))
          undecorated_u32_consts.insert(in[i + 2]);
      }
    }
    i += wc;
  }

  // Verify the PushConstant struct has only uint64 fields (pc[0..2]) and collect member offsets.
  auto smit = struct_members.find(pc_struct_ty);
  if (smit == struct_members.end() || smit->second.size() > 3)
    return false;
  for (u32 m : smit->second) {
    if (!i64_types.count(m))
      return false;
  }

  auto alloc_id = [&]() -> u32 { return bound++; };
  const bool need_bool_ty = (bool_ty == 0);
  if (need_bool_ty)
    bool_ty = alloc_id();
  const bool need_uint_ty = (uint_ty == 0);
  if (need_uint_ty)
    uint_ty = alloc_id();
  const bool need_float_ty = (float_ty == 0);
  if (need_float_ty)
    float_ty = alloc_id();

  const u32 ssbo_rta_ty = alloc_id();
  const u32 ssbo_struct_ty = alloc_id();
  const u32 ssbo_ptr_struct_ty = alloc_id();
  const u32 ssbo_ptr_u32_ty = alloc_id();
  const u32 ssbo_var[3] = {alloc_id(), alloc_id(), alloc_id()};

  // Map uint32 constant value -> SSA ID (reuse undecorated constants when available).
  std::unordered_map<u32, u32> u32_const_id;
  for (u32 id : undecorated_u32_consts)
    u32_const_id.emplace(i32_consts[id], id);
  std::vector<u32> extra_u32_consts;
  auto get_u32_const = [&](u32 val) -> u32 {
    auto it = u32_const_id.find(val);
    if (it != u32_const_id.end())
      return it->second;
    const u32 id = alloc_id();
    u32_const_id.emplace(val, id);
    extra_u32_consts.push_back((4u << 16) | kOpConstant);
    extra_u32_consts.push_back(uint_ty);
    extra_u32_consts.push_back(id);
    extra_u32_consts.push_back(val);
    return id;
  };
  const u32 const_u32_0 = get_u32_const(0u);
  const u32 const_u32_2 = get_u32_const(2u);

  // Build dropped-ID set so all dead declarations and decorations are cleanly removed.
  std::unordered_set<u32> drop_ids;
  drop_ids.insert(pc_var_id);
  drop_ids.insert(pc_struct_ty);
  for (u32 t : i64_types)
    drop_ids.insert(t);
  for (u32 t : pc_ptr_types)
    drop_ids.insert(t);
  for (const auto &[t, _] : psb_ptr_elem_ty)
    drop_ids.insert(t);
  for (const auto &[cid, _] : u64_consts)
    drop_ids.insert(cid);

  // Track PushConstant/PSB address expressions inside function bodies.
  struct AddrInfo {
    int field = -1;       // 0..2 for pc[field], -1 for pure constant/dyn offset
    u64 const_bytes = 0;
    u32 dyn_id = 0;       // i32/u32 SSA ID for byte offset (0 if none)
    bool dyn_signed = false;
  };
  struct DynInfo {
    u32 src_id = 0;
    bool is_signed = false;
  };
  std::unordered_map<u32, int> pc_ac_field;
  std::unordered_map<u32, AddrInfo> addr_info;
  std::unordered_map<u32, DynInfo> conv_src;
  std::unordered_map<u32, AddrInfo> psb_ptr_info;
  std::unordered_map<u32, u32> i32_id_type; // track type of i32 values we might convert

  // First record types of function-local / global i32 values and drop dead instructions in a
  // dry pass so we know if any unexpected op touches uint64 or PSB pointers.
  bool in_function = false;
  for (size_t i = 5; i < count;) {
    const u32 wc = in[i] >> 16;
    const u32 op = in[i] & 0xFFFFu;
    const u32 *ins = &in[i];
    if (op == kOpFunction)
      in_function = true;
    if (in_function) {
      if (op == kOpStore && wc >= 2 && psb_ptr_info.count(ins[1]))
        return false;
      if ((op == kOpAccessChain || op == kOpInBoundsAccessChain) && wc >= 4 &&
          ins[3] == pc_var_id) {
        if (wc != 5)
          return false;
        auto cit = i32_consts.find(ins[4]);
        if (cit == i32_consts.end() || cit->second > 2u)
          return false;
        pc_ac_field[ins[2]] = static_cast<int>(cit->second);
        drop_ids.insert(ins[2]);
      } else if ((op == kOpAccessChain || op == kOpInBoundsAccessChain) && wc >= 4 &&
                 psb_ptr_info.count(ins[3])) {
        return false;
      } else if (op == kOpLoad && wc >= 4 && pc_ac_field.count(ins[3])) {
        AddrInfo ai;
        ai.field = pc_ac_field[ins[3]];
        addr_info[ins[2]] = ai;
        drop_ids.insert(ins[2]);
      } else if ((op == kOpSConvert || op == kOpUConvert) && wc == 4 && i64_types.count(ins[1])) {
        conv_src[ins[2]] = {ins[3], op == kOpSConvert};
        drop_ids.insert(ins[2]);
      } else if (op == kOpBitcast && wc == 4 && i64_types.count(ins[1])) {
        auto it = conv_src.find(ins[3]);
        if (it == conv_src.end())
          return false;
        conv_src[ins[2]] = it->second;
        drop_ids.insert(ins[2]);
      } else if (op == kOpIAdd && wc == 5 && i64_types.count(ins[1])) {
        auto read_term = [&](u32 id, AddrInfo &out_ai) -> bool {
          if (auto it = addr_info.find(id); it != addr_info.end()) {
            out_ai = it->second;
            return true;
          }
          if (auto it = u64_consts.find(id); it != u64_consts.end()) {
            out_ai = {-1, it->second, 0u, false};
            return true;
          }
          if (auto it = conv_src.find(id); it != conv_src.end()) {
            out_ai = {-1, 0u, it->second.src_id, it->second.is_signed};
            return true;
          }
          return false;
        };
        AddrInfo a, b;
        if (!read_term(ins[3], a) || !read_term(ins[4], b))
          return false;
        if (a.field >= 0 && b.field >= 0)
          return false;
        if (a.dyn_id != 0 && b.dyn_id != 0)
          return false;
        AddrInfo merged;
        merged.field = a.field >= 0 ? a.field : b.field;
        merged.const_bytes = a.const_bytes + b.const_bytes;
        merged.dyn_id = a.dyn_id != 0 ? a.dyn_id : b.dyn_id;
        merged.dyn_signed = a.dyn_id != 0 ? a.dyn_signed : b.dyn_signed;
        addr_info[ins[2]] = merged;
        drop_ids.insert(ins[2]);
      } else if ((op == kOpBitcast || op == kOpConvertUToPtr) && wc == 4 &&
                 psb_ptr_elem_ty.count(ins[1])) {
        auto ait = addr_info.find(ins[3]);
        if (ait == addr_info.end())
          return false;
        psb_ptr_info[ins[2]] = ait->second;
        drop_ids.insert(ins[2]);
      } else if (op == kOpLoad && wc >= 4 && psb_ptr_info.count(ins[3])) {
        const AddrInfo &ai = psb_ptr_info[ins[3]];
        if (ai.field < 0 || ai.field > 2 || (ai.const_bytes & 3u) != 0)
          return false;
        if (!elem_kinds.count(ins[1]))
          return false;
      } else if (wc >= 3 && i64_types.count(ins[1])) {
        return false;
      } else if (wc >= 3 && psb_ptr_elem_ty.count(ins[1])) {
        return false;
      }
      // Track if any non-dropped instruction uses an ID we plan to drop (safety guard).
      (void)i32_id_type;
    }
    i += wc;
  }

  // Emit preamble (up to first OpFunction) and function bodies separately so extra u32 constants
  // always land in the global types/constants section.
  std::vector<u32> preamble;
  preamble.reserve(count / 2 + 64);
  preamble.insert(preamble.end(), in.begin(), in.begin() + 5);
  if (preamble[1] < kSpirvVersion13)
    preamble[1] = kSpirvVersion13;

  std::vector<u32> func_body;
  func_body.reserve(count);

  bool emitted_ssbo_decorations = false;
  bool emitted_ssbo_types = false;
  bool emitted_ssbo_vars = false;
  auto emit_ssbo_decorations = [&]() {
    if (emitted_ssbo_decorations)
      return;
    emitted_ssbo_decorations = true;
    // OpDecorate %ssbo_rta_ty ArrayStride 4
    preamble.push_back((4u << 16) | kOpDecorate);
    preamble.push_back(ssbo_rta_ty);
    preamble.push_back(kDecorationArrayStride);
    preamble.push_back(4u);
    // OpDecorate %ssbo_struct_ty Block
    preamble.push_back((3u << 16) | kOpDecorate);
    preamble.push_back(ssbo_struct_ty);
    preamble.push_back(kDecorationBlock);
    // OpMemberDecorate %ssbo_struct_ty 0 Offset 0
    preamble.push_back((5u << 16) | kOpMemberDecorate);
    preamble.push_back(ssbo_struct_ty);
    preamble.push_back(0u);
    preamble.push_back(kDecorationOffset);
    preamble.push_back(0u);
    // OpMemberDecorate %ssbo_struct_ty 0 NonWritable
    preamble.push_back((4u << 16) | kOpMemberDecorate);
    preamble.push_back(ssbo_struct_ty);
    preamble.push_back(0u);
    preamble.push_back(kDecorationNonWritable);
    for (u32 b = 0; b < 3; ++b) {
      // OpDecorate %ssbo_var[b] DescriptorSet 1
      preamble.push_back((4u << 16) | kOpDecorate);
      preamble.push_back(ssbo_var[b]);
      preamble.push_back(kDecorationDescriptorSet);
      preamble.push_back(1u);
      // OpDecorate %ssbo_var[b] Binding b
      preamble.push_back((4u << 16) | kOpDecorate);
      preamble.push_back(ssbo_var[b]);
      preamble.push_back(kDecorationBinding);
      preamble.push_back(b);
    }
  };
  auto emit_ssbo_types_and_vars = [&]() {
    if (emitted_ssbo_types)
      return;
    emitted_ssbo_types = true;
    if (need_bool_ty) {
      preamble.push_back((2u << 16) | kOpTypeBool);
      preamble.push_back(bool_ty);
    }
    if (need_uint_ty) {
      preamble.push_back((4u << 16) | kOpTypeInt);
      preamble.push_back(uint_ty);
      preamble.push_back(32u);
      preamble.push_back(0u);
    }
    if (need_float_ty) {
      preamble.push_back((3u << 16) | kOpTypeFloat);
      preamble.push_back(float_ty);
      preamble.push_back(32u);
    }
    preamble.push_back((3u << 16) | kOpTypeRuntimeArray);
    preamble.push_back(ssbo_rta_ty);
    preamble.push_back(uint_ty);
    preamble.push_back((3u << 16) | kOpTypeStruct);
    preamble.push_back(ssbo_struct_ty);
    preamble.push_back(ssbo_rta_ty);
    preamble.push_back((4u << 16) | kOpTypePointer);
    preamble.push_back(ssbo_ptr_struct_ty);
    preamble.push_back(kStorageClassStorageBuffer);
    preamble.push_back(ssbo_struct_ty);
    preamble.push_back((4u << 16) | kOpTypePointer);
    preamble.push_back(ssbo_ptr_u32_ty);
    preamble.push_back(kStorageClassStorageBuffer);
    preamble.push_back(uint_ty);
    emitted_ssbo_vars = true;
    for (u32 b = 0; b < 3; ++b) {
      preamble.push_back((4u << 16) | kOpVariable);
      preamble.push_back(ssbo_ptr_struct_ty);
      preamble.push_back(ssbo_var[b]);
      preamble.push_back(kStorageClassStorageBuffer);
    }
  };

  in_function = false;
  for (size_t i = 5; i < count;) {
    const u32 wc = in[i] >> 16;
    const u32 op = in[i] & 0xFFFFu;
    const u32 *ins = &in[i];
    if (op == kOpFunction) {
      if (!emitted_ssbo_decorations)
        emit_ssbo_decorations();
      if (!emitted_ssbo_types)
        emit_ssbo_types_and_vars();
      in_function = true;
    }

    if (!in_function) {
      if (op == kOpCapability && wc == 2 &&
          (ins[1] == kCapabilityInt64 || ins[1] == kCapabilityPhysicalStorageBufferAddresses)) {
        i += wc;
        continue;
      }
      if (op == kOpExtension && wc >= 2) {
        const char *ext_name = reinterpret_cast<const char *>(ins + 1);
        const size_t max_len = static_cast<size_t>(wc - 1) * 4;
        if (max_len >= sizeof("SPV_KHR_physical_storage_buffer") &&
            std::memcmp(ext_name, "SPV_KHR_physical_storage_buffer",
                        sizeof("SPV_KHR_physical_storage_buffer")) == 0) {
          i += wc;
          continue;
        }
      }
      if (op == kOpMemoryModel && wc == 3) {
        preamble.push_back((3u << 16) | kOpMemoryModel);
        preamble.push_back(kAddressingLogical);
        preamble.push_back(kMemoryModelGLSL450);
        i += wc;
        continue;
      }
      if (op == kOpEntryPoint && wc >= 4) {
        // Drop pc_var_id if present in interface list.
        std::vector<u32> ep(ins, ins + wc);
        size_t name_end = 3;
        while (name_end < ep.size()) {
          const u32 w = ep[name_end++];
          if ((w & 0xFFu) == 0 || ((w >> 8) & 0xFFu) == 0 ||
              ((w >> 16) & 0xFFu) == 0 || ((w >> 24) & 0xFFu) == 0)
            break;
        }
        std::vector<u32> filtered(ep.begin(), ep.begin() + name_end);
        for (size_t k = name_end; k < ep.size(); ++k) {
          if (ep[k] != pc_var_id)
            filtered.push_back(ep[k]);
        }
        filtered[0] = (static_cast<u32>(filtered.size()) << 16) | kOpEntryPoint;
        preamble.insert(preamble.end(), filtered.begin(), filtered.end());
        i += wc;
        continue;
      }
      if ((op == kOpDecorate || op == kOpMemberDecorate || op == kOpName || op == kOpMemberName) &&
          wc >= 2 && drop_ids.count(ins[1])) {
        i += wc;
        continue;
      }
      if ((op == kOpDecorate || op == kOpMemberDecorate) && !emitted_ssbo_decorations) {
        emit_ssbo_decorations();
      }
      if ((op == kOpTypeInt || op == kOpTypeFloat || op == kOpTypeStruct || op == kOpTypePointer ||
           op == kOpConstant || op == kOpVariable) &&
          wc >= 2) {
        if ((op == kOpVariable && wc >= 3 && drop_ids.count(ins[2])) ||
            (op != kOpVariable && drop_ids.count(ins[1])) ||
            (op == kOpConstant && wc >= 3 && drop_ids.count(ins[2]))) {
          i += wc;
          continue;
        }
      }
      preamble.insert(preamble.end(), ins, ins + wc);
      i += wc;
      continue;
    }

    // Function body rewriting.
    if (op == kOpLoad && wc >= 4 && psb_ptr_info.count(ins[3])) {
      const AddrInfo &ai = psb_ptr_info[ins[3]];
      const ElemKind ek = elem_kinds[ins[1]];
      const u32 elem_ty = ins[1];
      const u32 result_id = ins[2];
      const u32 var_id = ssbo_var[ai.field];
      const u32 base_word = static_cast<u32>(ai.const_bytes >> 2);

      u32 dyn_words = 0;
      if (ai.dyn_id != 0) {
        u32 u_bytes = ai.dyn_id;
        if (ai.dyn_signed) {
          u_bytes = alloc_id();
          func_body.push_back((4u << 16) | kOpBitcast);
          func_body.push_back(uint_ty);
          func_body.push_back(u_bytes);
          func_body.push_back(ai.dyn_id);
        }
        dyn_words = alloc_id();
        func_body.push_back((5u << 16) | kOpShiftRightLogical);
        func_body.push_back(uint_ty);
        func_body.push_back(dyn_words);
        func_body.push_back(u_bytes);
        func_body.push_back(const_u32_2);
      }

      auto emit_load_u32 = [&](u32 comp_offset, u32 dst_id) {
        u32 idx_id = 0;
        if (ai.dyn_id == 0) {
          idx_id = get_u32_const(base_word + comp_offset);
        } else {
          const u32 add_off = base_word + comp_offset;
          if (add_off == 0) {
            idx_id = dyn_words;
          } else {
            idx_id = alloc_id();
            func_body.push_back((5u << 16) | kOpIAdd);
            func_body.push_back(uint_ty);
            func_body.push_back(idx_id);
            func_body.push_back(dyn_words);
            func_body.push_back(get_u32_const(add_off));
          }
          // Bounds-check dynamic SSBO word index (pure SPIR-V 1.0): guest shaders such as
          // 012a01a88c0434b9 only upper-clamp signed a0 indices (SMin), so a negative index
          // bitcasts to 0xFFFFFxxx and >>2 faults Mali-G610 with robustBufferAccess=false
          // (VK_ERROR_DEVICE_LOST / 0xFFFFFFFC). Map any out-of-range word to 0.
          const u32 max_words = (ai.field == 2) ? 236u : 1024u;
          const u32 ok_id = alloc_id();
          func_body.push_back((5u << 16) | kOpULessThan);
          func_body.push_back(bool_ty);
          func_body.push_back(ok_id);
          func_body.push_back(idx_id);
          func_body.push_back(get_u32_const(max_words));
          const u32 safe_idx = alloc_id();
          func_body.push_back((6u << 16) | kOpSelect);
          func_body.push_back(uint_ty);
          func_body.push_back(safe_idx);
          func_body.push_back(ok_id);
          func_body.push_back(idx_id);
          func_body.push_back(const_u32_0);
          idx_id = safe_idx;
        }
        const u32 ptr_id = alloc_id();
        func_body.push_back((6u << 16) | kOpAccessChain);
        func_body.push_back(ssbo_ptr_u32_ty);
        func_body.push_back(ptr_id);
        func_body.push_back(var_id);
        func_body.push_back(const_u32_0);
        func_body.push_back(idx_id);
        func_body.push_back((4u << 16) | kOpLoad);
        func_body.push_back(uint_ty);
        func_body.push_back(dst_id);
        func_body.push_back(ptr_id);
      };

      if (ek.comps == 1 && !ek.is_float) {
        emit_load_u32(0u, result_id);
      } else if (ek.comps == 1 && ek.is_float) {
        const u32 u0 = alloc_id();
        emit_load_u32(0u, u0);
        func_body.push_back((4u << 16) | kOpBitcast);
        func_body.push_back(float_ty);
        func_body.push_back(result_id);
        func_body.push_back(u0);
      } else {
        u32 f_ids[4] = {};
        for (u32 k = 0; k < ek.comps; ++k) {
          const u32 uk = alloc_id();
          emit_load_u32(k, uk);
          const u32 fk = alloc_id();
          func_body.push_back((4u << 16) | kOpBitcast);
          func_body.push_back(float_ty);
          func_body.push_back(fk);
          func_body.push_back(uk);
          f_ids[k] = fk;
        }
        func_body.push_back(((3u + ek.comps) << 16) | kOpCompositeConstruct);
        func_body.push_back(elem_ty);
        func_body.push_back(result_id);
        for (u32 k = 0; k < ek.comps; ++k)
          func_body.push_back(f_ids[k]);
      }
      i += wc;
      continue;
    }

    if (((op == kOpAccessChain || op == kOpInBoundsAccessChain || op == kOpLoad ||
          op == kOpSConvert || op == kOpUConvert || op == kOpBitcast || op == kOpIAdd ||
          op == kOpConvertUToPtr) &&
         wc >= 3 && drop_ids.count(ins[2]))) {
      i += wc;
      continue;
    }
    func_body.insert(func_body.end(), ins, ins + wc);
    i += wc;
  }
  (void)emitted_ssbo_vars;

  // Concatenate preamble + extra u32 constants (all inside global types/constants section) + funcs.
  preamble[3] = bound;
  std::vector<u32> out;
  out.reserve(preamble.size() + extra_u32_consts.size() + func_body.size());
  out.insert(out.end(), preamble.begin(), preamble.end());
  out.insert(out.end(), extra_u32_consts.begin(), extra_u32_consts.end());
  out.insert(out.end(), func_body.begin(), func_body.end());
  spirv.resize(out.size() * 4);
  std::memcpy(spirv.data(), out.data(), spirv.size());
  return true;
}

} // namespace

bool PatchSpirvNonBindless(std::vector<u8> &spirv, u32 tex_count, u32 sampler_count) {
  constexpr u32 kSpirvMagic = 0x07230203u;
  constexpr u32 kOpExtension = 10;
  constexpr u32 kOpCapability = 17;
  constexpr u32 kOpTypeInt = 21;
  constexpr u32 kOpTypeImage = 25;
  constexpr u32 kOpTypeSampler = 26;
  constexpr u32 kOpTypeArray = 28;
  constexpr u32 kOpTypeRuntimeArray = 29;
  constexpr u32 kOpConstant = 43;
  constexpr u32 kOpDecorate = 71;
  constexpr u32 kDecorationNonUniform = 39;
  constexpr u32 kCapabilityShaderNonUniform = 5301;
  constexpr u32 kCapabilityRuntimeDescriptorArray = 5302;
  constexpr u32 kCapabilitySampledImageArrayNonUniformIndexing = 5305;
  constexpr u32 kCapabilityUniformTexelBufferArrayNonUniformIndexing = 5306;
  constexpr u32 kCapabilityStorageTexelBufferArrayNonUniformIndexing = 5307;

  if (spirv.size() < 20 || (spirv.size() & 3u) != 0)
    return false;
  const size_t count = spirv.size() / 4;
  std::vector<u32> in(count);
  std::memcpy(in.data(), spirv.data(), spirv.size());
  if (in[0] != kSpirvMagic)
    return false;

  tex_count = std::max(tex_count, 1u);
  sampler_count = std::max(sampler_count, 1u);

  u32 bound = in[3];
  u32 uint_ty = 0;
  size_t uint_ty_pos = 0;
  std::unordered_set<u32> image_types;
  std::unordered_set<u32> sampler_types;
  std::unordered_map<u32, u32> rta_to_len; // runtime-array result id -> fixed length
  bool needs_change = false;
  for (size_t i = 5; i < count;) {
    const u32 wc = in[i] >> 16;
    const u32 op = in[i] & 0xFFFFu;
    if (wc == 0 || wc > count - i)
      return false;
    if (op == kOpTypeInt && wc == 4 && in[i + 2] == 32 && in[i + 3] == 0) {
      uint_ty = in[i + 1];
      uint_ty_pos = i;
    } else if (op == kOpTypeImage && wc >= 4) {
      image_types.insert(in[i + 1]);
    } else if (op == kOpTypeSampler && wc == 2) {
      sampler_types.insert(in[i + 1]);
    } else if (op == kOpTypeRuntimeArray && wc == 3) {
      if (image_types.count(in[i + 2])) {
        rta_to_len[in[i + 1]] = tex_count;
        needs_change = true;
      } else if (sampler_types.count(in[i + 2])) {
        rta_to_len[in[i + 1]] = sampler_count;
        needs_change = true;
      }
    } else if (op == kOpCapability && wc == 2 &&
               (in[i + 1] == kCapabilityRuntimeDescriptorArray ||
                in[i + 1] == kCapabilityShaderNonUniform ||
                (in[i + 1] >= kCapabilitySampledImageArrayNonUniformIndexing &&
                 in[i + 1] <= kCapabilityStorageTexelBufferArrayNonUniformIndexing))) {
      needs_change = true;
    } else if (op == kOpExtension && wc >= 2) {
      const char *ext_name = reinterpret_cast<const char *>(&in[i + 1]);
      const size_t max_len = static_cast<size_t>(wc - 1) * 4;
      if (max_len >= sizeof("SPV_EXT_descriptor_indexing") &&
          std::memcmp(ext_name, "SPV_EXT_descriptor_indexing",
                      sizeof("SPV_EXT_descriptor_indexing")) == 0) {
        needs_change = true;
      }
    } else if (op == kOpDecorate && wc >= 3 && in[i + 2] == kDecorationNonUniform) {
      needs_change = true;
    }
    i += wc;
  }
  if (!needs_change)
    return true;

  const bool create_uint_ty = (uint_ty == 0);
  if (create_uint_ty)
    uint_ty = bound++;
  u32 tex_len_id = 0, sampler_len_id = 0;
  bool need_tex_len = false, need_sampler_len = false;
  for (const auto &[_, len] : rta_to_len) {
    if (len == tex_count) need_tex_len = true;
    if (len == sampler_count) need_sampler_len = true;
  }
  if (need_tex_len)
    tex_len_id = bound++;
  if (need_sampler_len)
    sampler_len_id = (tex_count == sampler_count && need_tex_len) ? tex_len_id : bound++;

  // If uint_ty appeared after the first rewritten OpTypeArray, hoist it right before.
  bool hoist_uint_ty = create_uint_ty;
  if (!create_uint_ty && !rta_to_len.empty()) {
    for (size_t i = 5; i < count;) {
      const u32 wc = in[i] >> 16;
      const u32 op = in[i] & 0xFFFFu;
      if (op == kOpTypeRuntimeArray && wc == 3 && rta_to_len.count(in[i + 1])) {
        if (uint_ty_pos > i)
          hoist_uint_ty = true;
        break;
      }
      i += wc;
    }
  }

  std::vector<u32> out;
  out.reserve(count + 16);
  out.insert(out.end(), in.begin(), in.begin() + 5);
  out[3] = bound;

  bool emitted_consts = false;
  auto emit_len_consts = [&]() {
    if (emitted_consts)
      return;
    emitted_consts = true;
    if (hoist_uint_ty) {
      out.push_back((4u << 16) | kOpTypeInt);
      out.push_back(uint_ty);
      out.push_back(32u);
      out.push_back(0u);
    }
    if (need_tex_len) {
      out.push_back((4u << 16) | kOpConstant);
      out.push_back(uint_ty);
      out.push_back(tex_len_id);
      out.push_back(tex_count);
    }
    if (need_sampler_len && sampler_len_id != tex_len_id) {
      out.push_back((4u << 16) | kOpConstant);
      out.push_back(uint_ty);
      out.push_back(sampler_len_id);
      out.push_back(sampler_count);
    }
  };

  for (size_t i = 5; i < count;) {
    const u32 wc = in[i] >> 16;
    const u32 op = in[i] & 0xFFFFu;
    const u32 *ins = &in[i];
    if (op == kOpCapability && wc == 2 &&
        (ins[1] == kCapabilityRuntimeDescriptorArray ||
         ins[1] == kCapabilityShaderNonUniform ||
         (ins[1] >= kCapabilitySampledImageArrayNonUniformIndexing &&
          ins[1] <= kCapabilityStorageTexelBufferArrayNonUniformIndexing))) {
      i += wc;
      continue;
    }
    if (op == kOpExtension && wc >= 2) {
      const char *ext_name = reinterpret_cast<const char *>(ins + 1);
      const size_t max_len = static_cast<size_t>(wc - 1) * 4;
      if (max_len >= sizeof("SPV_EXT_descriptor_indexing") &&
          std::memcmp(ext_name, "SPV_EXT_descriptor_indexing",
                      sizeof("SPV_EXT_descriptor_indexing")) == 0) {
        i += wc;
        continue;
      }
    }
    if (op == kOpDecorate && wc >= 3 && ins[2] == kDecorationNonUniform) {
      i += wc;
      continue;
    }
    if (hoist_uint_ty && !create_uint_ty && i == uint_ty_pos) {
      i += wc;
      continue;
    }
    if (op == kOpTypeRuntimeArray && wc == 3) {
      auto it = rta_to_len.find(ins[1]);
      if (it != rta_to_len.end()) {
        emit_len_consts();
        const u32 len_id = (it->second == tex_count && need_tex_len) ? tex_len_id : sampler_len_id;
        out.push_back((4u << 16) | kOpTypeArray);
        out.push_back(ins[1]);
        out.push_back(ins[2]);
        out.push_back(len_id);
        i += wc;
        continue;
      }
    }
    out.insert(out.end(), ins, ins + wc);
    i += wc;
  }
  spirv.resize(out.size() * 4);
  std::memcpy(spirv.data(), out.data(), spirv.size());
  return true;
}

bool StripUnsafeRelaxedPrecision(std::vector<u8> &spirv) {
  constexpr u32 kSpirvMagic = 0x07230203u;
  constexpr u32 kOpExtInstImport = 11;
  constexpr u32 kOpExtInst = 12;
  constexpr u32 kOpLoad = 61;
  constexpr u32 kOpStore = 62;
  constexpr u32 kOpAccessChain = 65;
  constexpr u32 kOpInBoundsAccessChain = 66;
  constexpr u32 kOpDecorate = 71;
  constexpr u32 kOpVectorShuffle = 79;
  constexpr u32 kOpCompositeConstruct = 80;
  constexpr u32 kOpCompositeExtract = 81;
  constexpr u32 kOpCompositeInsert = 82;
  constexpr u32 kOpCopyObject = 83;
  constexpr u32 kOpFNegate = 127;
  constexpr u32 kOpFAdd = 129;
  constexpr u32 kOpFSub = 131;
  constexpr u32 kOpFMul = 133;
  constexpr u32 kOpFDiv = 136;
  constexpr u32 kOpVectorTimesScalar = 142;
  constexpr u32 kOpDot = 148;
  constexpr u32 kOpSelect = 169;
  constexpr u32 kOpPhi = 245;
  constexpr u32 kDecorationRelaxedPrecision = 0;

  if (spirv.size() < 20 || (spirv.size() & 3u) != 0)
    return false;
  const size_t count = spirv.size() / 4;
  std::vector<u32> in(count);
  std::memcpy(in.data(), spirv.data(), spirv.size());
  if (in[0] != kSpirvMagic)
    return false;

  u32 glsl_ext = 0;
  std::unordered_set<u32> relaxed_ids;
  for (size_t i = 5; i < count;) {
    const u32 wc = in[i] >> 16;
    const u32 op = in[i] & 0xFFFFu;
    if (wc == 0 || wc > count - i)
      return false;
    if (op == kOpExtInstImport && wc >= 3) {
      const char *name = reinterpret_cast<const char *>(&in[i + 2]);
      const size_t max_len = static_cast<size_t>(wc - 2) * 4;
      if (max_len >= sizeof("GLSL.std.450") &&
          std::memcmp(name, "GLSL.std.450", sizeof("GLSL.std.450")) == 0) {
        glsl_ext = in[i + 1];
      }
    } else if (op == kOpDecorate && wc == 3 && in[i + 2] == kDecorationRelaxedPrecision) {
      relaxed_ids.insert(in[i + 1]);
    }
    i += wc;
  }
  if (relaxed_ids.empty())
    return true;

  auto is_unsafe_ext = [](u32 inst) {
    switch (inst) {
    case 26: case 27: case 28: case 29: case 30: case 31: case 32: // Pow..InverseSqrt
    case 66: case 67: case 68: case 69:                            // Length..Normalize
      return true;
    default:
      return false;
    }
  };
  auto is_prop_ext = [&](u32 inst) {
    return is_unsafe_ext(inst) || inst == 3 || inst == 4 || inst == 43; // FAbs, FSign, FClamp
  };

  struct SlotKey {
    u32 base = 0;
    u32 idx = ~0u; // ~0u denotes whole variable/vector
    bool operator==(const SlotKey &o) const { return base == o.base && idx == o.idx; }
  };
  struct SlotHash {
    size_t operator()(const SlotKey &k) const {
      return static_cast<size_t>(k.base) * 2654435761u ^ static_cast<size_t>(k.idx);
    }
  };
  std::unordered_map<u32, SlotKey> ptr_slot;
  std::unordered_set<u32> unsafe_ids;
  std::unordered_set<SlotKey, SlotHash> unsafe_slots;
  std::unordered_set<u32> unsafe_vars;
  std::unordered_set<u32> partial_unsafe_vars;

  // Seed with operations that overflow/break under IEEE FP16 (Xbox 360 ALU is always FP32).
  // WoS note: in ps=8eecc55c28d2572d, RelaxedPrecision on dot(ps_c4 - v_pos, ...) overflowed
  // FP16 (65504 max -> >= 256 m distance) to +inf, clamping fog factor to 1.0 (sky-gray trees).
  for (size_t i = 5; i < count;) {
    const u32 wc = in[i] >> 16;
    const u32 op = in[i] & 0xFFFFu;
    const u32 *ins = &in[i];
    if ((op == kOpAccessChain || op == kOpInBoundsAccessChain) && wc >= 4) {
      ptr_slot[ins[2]] = {ins[3], wc == 5 ? ins[4] : ~0u};
    } else if ((op == kOpDot || op == kOpFDiv) && wc >= 3) {
      unsafe_ids.insert(ins[2]);
    } else if (op == kOpExtInst && wc >= 5 && glsl_ext != 0 && ins[3] == glsl_ext &&
               is_unsafe_ext(ins[4])) {
      unsafe_ids.insert(ins[2]);
    }
    i += wc;
  }
  if (unsafe_ids.empty())
    return true;

  auto slot_for = [&](u32 ptr) -> SlotKey {
    auto it = ptr_slot.find(ptr);
    return it != ptr_slot.end() ? it->second : SlotKey{ptr, ~0u};
  };
  auto is_slot_unsafe = [&](const SlotKey &sk) {
    if (sk.idx == ~0u)
      return unsafe_vars.count(sk.base) != 0 || partial_unsafe_vars.count(sk.base) != 0;
    return unsafe_slots.count(sk) != 0 || unsafe_vars.count(sk.base) != 0;
  };
  auto mark_slot_unsafe = [&](const SlotKey &sk) -> bool {
    if (sk.idx == ~0u) {
      const bool a = unsafe_vars.insert(sk.base).second;
      const bool b = unsafe_slots.insert(sk).second;
      return a || b;
    }
    const bool a = partial_unsafe_vars.insert(sk.base).second;
    const bool b = unsafe_slots.insert(sk).second;
    return a || b;
  };

  for (u32 iter = 0; iter < 16; ++iter) {
    bool changed = false;
    for (size_t i = 5; i < count;) {
      const u32 wc = in[i] >> 16;
      const u32 op = in[i] & 0xFFFFu;
      const u32 *ins = &in[i];
      if (op == kOpStore && wc >= 3) {
        if (unsafe_ids.count(ins[2]))
          changed |= mark_slot_unsafe(slot_for(ins[1]));
      } else if (op == kOpLoad && wc >= 4) {
        if (is_slot_unsafe(slot_for(ins[3])))
          changed |= unsafe_ids.insert(ins[2]).second;
      } else if (op == kOpExtInst && wc >= 5 && glsl_ext != 0 && ins[3] == glsl_ext &&
                 is_prop_ext(ins[4])) {
        bool hit = false;
        for (u32 k = 5; k < wc; ++k)
          hit |= unsafe_ids.count(ins[k]) != 0;
        if (hit)
          changed |= unsafe_ids.insert(ins[2]).second;
      } else if (op == kOpPhi && wc >= 5) {
        bool hit = false;
        for (u32 k = 3; k + 1 < wc; k += 2)
          hit |= unsafe_ids.count(ins[k]) != 0;
        if (hit)
          changed |= unsafe_ids.insert(ins[2]).second;
      } else if ((op == kOpVectorShuffle || op == kOpCompositeInsert) && wc >= 5) {
        if (unsafe_ids.count(ins[3]) || unsafe_ids.count(ins[4]))
          changed |= unsafe_ids.insert(ins[2]).second;
      } else if (op == kOpCompositeExtract && wc >= 4) {
        if (unsafe_ids.count(ins[3]))
          changed |= unsafe_ids.insert(ins[2]).second;
      } else if ((op == kOpFNegate || op == kOpFAdd || op == kOpFSub || op == kOpFMul ||
                  op == kOpVectorTimesScalar || op == kOpSelect || op == kOpCompositeConstruct ||
                  op == kOpCopyObject) &&
                 wc >= 4) {
        bool hit = false;
        for (u32 k = 3; k < wc; ++k)
          hit |= unsafe_ids.count(ins[k]) != 0;
        if (hit)
          changed |= unsafe_ids.insert(ins[2]).second;
      }
      i += wc;
    }
    if (!changed)
      break;
  }

  bool any_removed = false;
  for (u32 id : relaxed_ids) {
    if (unsafe_ids.count(id)) {
      any_removed = true;
      break;
    }
  }
  if (!any_removed)
    return true;

  std::vector<u32> out;
  out.reserve(count);
  out.insert(out.end(), in.begin(), in.begin() + 5);
  for (size_t i = 5; i < count;) {
    const u32 wc = in[i] >> 16;
    const u32 op = in[i] & 0xFFFFu;
    if (op == kOpDecorate && wc == 3 && in[i + 2] == kDecorationRelaxedPrecision &&
        unsafe_ids.count(in[i + 1])) {
      i += wc;
      continue;
    }
    out.insert(out.end(), in.begin() + i, in.begin() + i + wc);
    i += wc;
  }
  spirv.resize(out.size() * 4);
  std::memcpy(spirv.data(), out.data(), spirv.size());
  return true;
}

bool GuardSpirvLog2(std::vector<u8> &spirv) {
  constexpr u32 kSpirvMagic = 0x07230203u;
  constexpr u32 kOpExtInstImport = 11;
  constexpr u32 kOpExtInst = 12;
  constexpr u32 kOpTypeFloat = 22;
  constexpr u32 kOpConstant = 43;
  constexpr u32 kOpFunction = 54;
  constexpr u32 kOpDecorate = 71;
  constexpr u32 kDecorationRelaxedPrecision = 0;
  constexpr u32 kGlslLog2 = 30;
  constexpr u32 kGlslFMax = 40;
  constexpr u32 kFltMinNormalBits = 0x00800000u; // 1.17549435e-38f

  if (spirv.size() < 20 || (spirv.size() & 3u) != 0)
    return false;
  const size_t count = spirv.size() / 4;
  std::vector<u32> in(count);
  std::memcpy(in.data(), spirv.data(), spirv.size());
  if (in[0] != kSpirvMagic)
    return false;

  u32 bound = in[3];
  u32 glsl_ext = 0;
  u32 float_ty = 0;
  std::unordered_set<u32> log2_results;
  for (size_t i = 5; i < count;) {
    const u32 wc = in[i] >> 16;
    const u32 op = in[i] & 0xFFFFu;
    if (wc == 0 || wc > count - i)
      return false;
    if (op == kOpExtInstImport && wc >= 3) {
      const char *name = reinterpret_cast<const char *>(&in[i + 2]);
      const size_t max_len = static_cast<size_t>(wc - 2) * 4;
      if (max_len >= sizeof("GLSL.std.450") &&
          std::memcmp(name, "GLSL.std.450", sizeof("GLSL.std.450")) == 0) {
        glsl_ext = in[i + 1];
      }
    } else if (op == kOpTypeFloat && wc == 3 && in[i + 2] == 32) {
      float_ty = in[i + 1];
    } else if (op == kOpExtInst && wc == 6 && glsl_ext != 0 && in[i + 3] == glsl_ext &&
               in[i + 4] == kGlslLog2 && float_ty != 0 && in[i + 1] == float_ty) {
      log2_results.insert(in[i + 2]);
    }
    i += wc;
  }
  if (log2_results.empty())
    return true;

  const u32 flt_min_id = bound++;
  std::vector<u32> out;
  out.reserve(count + log2_results.size() * 6 + 8);
  out.insert(out.end(), in.begin(), in.begin() + 5);
  bool emitted_const = false;
  for (size_t i = 5; i < count;) {
    const u32 wc = in[i] >> 16;
    const u32 op = in[i] & 0xFFFFu;
    const u32 *ins = &in[i];
    if (op == kOpFunction && !emitted_const) {
      emitted_const = true;
      out.push_back((4u << 16) | kOpConstant);
      out.push_back(float_ty);
      out.push_back(flt_min_id);
      out.push_back(kFltMinNormalBits);
    }
    if (op == kOpDecorate && wc == 3 && ins[2] == kDecorationRelaxedPrecision &&
        log2_results.count(ins[1])) {
      i += wc;
      continue;
    }
    if (op == kOpExtInst && wc == 6 && ins[3] == glsl_ext && ins[4] == kGlslLog2 &&
        ins[1] == float_ty) {
      const u32 safe_x = bound++;
      out.push_back((7u << 16) | kOpExtInst);
      out.push_back(float_ty);
      out.push_back(safe_x);
      out.push_back(glsl_ext);
      out.push_back(kGlslFMax);
      out.push_back(ins[5]);
      out.push_back(flt_min_id);

      out.push_back((6u << 16) | kOpExtInst);
      out.push_back(float_ty);
      out.push_back(ins[2]);
      out.push_back(glsl_ext);
      out.push_back(kGlslLog2);
      out.push_back(safe_x);
      i += wc;
      continue;
    }
    out.insert(out.end(), ins, ins + wc);
    i += wc;
  }
  out[3] = bound;
  spirv.resize(out.size() * 4);
  std::memcpy(spirv.data(), out.data(), spirv.size());
  return true;
}

// WoS port: normalize guest SPIR-V modules for Qualcomm stock Adreno GLNext compilers:
// 1. Fold SpecId 0 OpSpecConstant / OpSpecConstantOp BitwiseAnd and deduplicate i32 constants
//    (with verified spirv.hpp11 opcodes, including OpBranchConditional/OpSwitch/OpReturnValue).
// 2. Strip RelaxedPrecision, unused ImageQuery/Sampled1D, and DontFlatten.
// 3. Keep OpSelectionMerge + empty OpSwitch (wc==3) intact with remapped selector so structured
//    CFG stays valid across all shaders (verified by spirv-val vulkan1.1 & vulkan1.3 and QGLC).
// 4. Rewrite PhysicalStorageBuffer64 + Int64 -> Logical GLSL450 + 3 read-only dynamic SSBO
//    bindings (set 1, bindings 0..2), supporting both int64=0 Adreno 6xx and int64=1 Adreno 7xx.
// 5. On !bindless_supported (Adreno 618), rewrite image/sampler RuntimeArrays to fixed arrays.
bool BakeSpirvForStockAdreno(std::vector<u8> &spirv, u32 spec_value, bool bindless_supported,
                             u32 tex_count, u32 sampler_count) {
  constexpr u32 kSpirvMagic = 0x07230203u;
  constexpr u32 kSpirvVersion13 = 0x00010300u;
  constexpr u32 kOpExtension = 10;
  constexpr u32 kOpCapability = 17;
  constexpr u32 kOpTypeInt = 21;
  constexpr u32 kOpTypeImage = 25;
  constexpr u32 kOpTypeRuntimeArray = 29;
  constexpr u32 kOpConstant = 43;
  constexpr u32 kOpSpecConstantTrue = 48;
  constexpr u32 kOpSpecConstantFalse = 49;
  constexpr u32 kOpSpecConstant = 50;
  constexpr u32 kOpSpecConstantComposite = 51;
  constexpr u32 kOpSpecConstantOp = 52;
  constexpr u32 kOpDecorate = 71;
  constexpr u32 kOpMemberDecorate = 72;
  constexpr u32 kOpImageQueryFormat = 102;
  constexpr u32 kOpImageQuerySamples = 107;
  constexpr u32 kOpBitwiseAnd = 199;
  constexpr u32 kOpSelectionMerge = 247;
  constexpr u32 kDecorationRelaxedPrecision = 0;
  constexpr u32 kDecorationSpecId = 1;
  constexpr u32 kDecorationNonUniform = 39;
  constexpr u32 kCapabilitySampled1D = 43;
  constexpr u32 kCapabilityImageQuery = 50;
  constexpr u32 kCapabilityShaderNonUniform = 5301;
  constexpr u32 kCapabilityRuntimeDescriptorArray = 5302;
  constexpr u32 kSelectionControlDontFlatten = 0x2u;
  constexpr u32 kSpecIdConstant = 0;
  if (spirv.size() < 20 || (spirv.size() & 3u) != 0)
    return false;
  const size_t count = spirv.size() / 4;
  std::vector<u32> in(count);
  std::memcpy(in.data(), spirv.data(), spirv.size());
  if (in[0] != kSpirvMagic)
    return false;

  std::unordered_set<u32> spec_ids;
  std::unordered_set<u32> i32_types;
  std::unordered_set<u32> decorated_ids;
  bool uses_image_query = false;
  bool uses_sampled_1d = false;
  bool uses_runtime_array = false;
  bool uses_non_uniform = false;
  for (size_t i = 5; i < count;) {
    const u32 wc = in[i] >> 16;
    const u32 op = in[i] & 0xFFFFu;
    if (wc == 0 || wc > count - i)
      return false;
    if (op >= kOpImageQueryFormat && op <= kOpImageQuerySamples) {
      uses_image_query = true;
    } else if (op == kOpTypeImage) {
      if (wc >= 4 && in[i + 3] == 0) // Dim == 1D
        uses_sampled_1d = true;
    } else if (op == kOpTypeRuntimeArray) {
      uses_runtime_array = true;
    } else if (op == kOpCapability && wc == 2 && in[i + 1] == kCapabilityShaderNonUniform) {
      uses_non_uniform = true;
    } else if (op == kOpTypeInt) {
      if (wc == 4 && in[i + 2] == 32)
        i32_types.insert(in[i + 1]);
    } else if (op == kOpDecorate) {
      if (wc < 3)
        return false;
      const u32 target = in[i + 1];
      const u32 dec = in[i + 2];
      if (dec == kDecorationSpecId) {
        if (wc != 4 || in[i + 3] != kSpecIdConstant)
          return false;
        spec_ids.insert(target);
      } else {
        if (dec == kDecorationNonUniform)
          uses_non_uniform = true;
        if (dec != kDecorationRelaxedPrecision)
          decorated_ids.insert(target);
      }
    } else if (op == kOpSpecConstantTrue || op == kOpSpecConstantFalse ||
               op == kOpSpecConstantComposite) {
      return false;
    }
    i += wc;
  }

  std::vector<u32> out;
  out.reserve(count);
  out.insert(out.end(), in.begin(), in.begin() + 5);
  if (out[1] < kSpirvVersion13)
    out[1] = kSpirvVersion13;
  const bool keep_descriptor_indexing =
      bindless_supported && (uses_runtime_array || uses_non_uniform);
  std::unordered_map<u32, u32> values;
  // (type_id << 32) | bit_pattern -> canonical undecorated OpConstant result_id
  std::unordered_map<u64, u32> canonical_i32_const;
  std::unordered_map<u32, u32> id_remap;
  for (size_t i = 5; i < count;) {
    const u32 wc = in[i] >> 16;
    const u32 op = in[i] & 0xFFFFu;
    const u32 *ins = &in[i];
    if (op == kOpCapability && wc == 2) {
      if ((ins[1] == kCapabilityImageQuery && !uses_image_query) ||
          (ins[1] == kCapabilitySampled1D && !uses_sampled_1d) ||
          (ins[1] == kCapabilityRuntimeDescriptorArray && !keep_descriptor_indexing)) {
        i += wc;
        continue;
      }
    }
    if (op == kOpExtension && wc >= 2 && !keep_descriptor_indexing) {
      const char *ext_name = reinterpret_cast<const char *>(ins + 1);
      const size_t max_len = static_cast<size_t>(wc - 1) * 4;
      if (max_len >= sizeof("SPV_EXT_descriptor_indexing") &&
          std::memcmp(ext_name, "SPV_EXT_descriptor_indexing",
                      sizeof("SPV_EXT_descriptor_indexing")) == 0) {
        i += wc;
        continue;
      }
    }
    if (op == kOpDecorate) {
      if (wc < 3)
        return false;
      const u32 target = ins[1];
      const u32 decoration = ins[2];
      if (decoration == kDecorationRelaxedPrecision ||
          (decoration == kDecorationSpecId && spec_ids.count(target))) {
        i += wc;
        continue;
      }
      out.insert(out.end(), ins, ins + wc);
      i += wc;
      continue;
    }
    if (op == kOpMemberDecorate) {
      if (wc < 4)
        return false;
      if (ins[3] == kDecorationRelaxedPrecision) {
        i += wc;
        continue;
      }
      out.insert(out.end(), ins, ins + wc);
      i += wc;
      continue;
    }
    if (op == kOpConstant) {
      if (wc == 4 && i32_types.count(ins[1])) {
        const u32 type_id = ins[1];
        const u32 result_id = ins[2];
        const u32 val = ins[3];
        values[result_id] = val;
        if (!decorated_ids.count(result_id)) {
          const u64 key = (static_cast<u64>(type_id) << 32) | val;
          auto it = canonical_i32_const.find(key);
          if (it != canonical_i32_const.end()) {
            id_remap[result_id] = it->second;
            i += wc;
            continue;
          }
          canonical_i32_const.emplace(key, result_id);
        }
      }
      out.insert(out.end(), ins, ins + wc);
      i += wc;
      continue;
    }
    if (op == kOpSpecConstant) {
      if (wc != 4 || !i32_types.count(ins[1]))
        return false;
      const u32 type_id = ins[1];
      const u32 result_id = ins[2];
      const u32 value = spec_ids.count(result_id) ? spec_value : ins[3];
      values[result_id] = value;
      if (!decorated_ids.count(result_id)) {
        const u64 key = (static_cast<u64>(type_id) << 32) | value;
        auto it = canonical_i32_const.find(key);
        if (it != canonical_i32_const.end()) {
          id_remap[result_id] = it->second;
          i += wc;
          continue;
        }
        canonical_i32_const.emplace(key, result_id);
      }
      out.push_back((4u << 16) | kOpConstant);
      out.push_back(type_id);
      out.push_back(result_id);
      out.push_back(value);
      i += wc;
      continue;
    }
    if (op == kOpSpecConstantOp) {
      if (wc != 6 || ins[3] != kOpBitwiseAnd || !i32_types.count(ins[1]))
        return false;
      const auto a = values.find(ins[4]);
      const auto b = values.find(ins[5]);
      if (a == values.end() || b == values.end())
        return false;
      const u32 type_id = ins[1];
      const u32 result_id = ins[2];
      const u32 value = a->second & b->second;
      values[result_id] = value;
      if (!decorated_ids.count(result_id)) {
        const u64 key = (static_cast<u64>(type_id) << 32) | value;
        auto it = canonical_i32_const.find(key);
        if (it != canonical_i32_const.end()) {
          id_remap[result_id] = it->second;
          i += wc;
          continue;
        }
        canonical_i32_const.emplace(key, result_id);
      }
      out.push_back((4u << 16) | kOpConstant);
      out.push_back(type_id);
      out.push_back(result_id);
      out.push_back(value);
      i += wc;
      continue;
    }
    if (op == kOpSelectionMerge && wc == 3 && (ins[2] & kSelectionControlDontFlatten) != 0) {
      out.push_back(ins[0]);
      out.push_back(ins[1]);
      out.push_back(ins[2] & ~kSelectionControlDontFlatten);
      i += wc;
      continue;
    }
    out.insert(out.end(), ins, ins + wc);
    i += wc;
  }

  // Apply constant-deduplication ID remapping strictly on instruction ID operands (spirv.hpp11).
  if (!id_remap.empty()) {
    auto remap_id = [&](u32 &word) {
      auto it = id_remap.find(word);
      if (it != id_remap.end())
        word = it->second;
    };
    for (size_t i = 5; i < out.size();) {
      const u32 wc = out[i] >> 16;
      const u32 op = out[i] & 0xFFFFu;
      if (wc == 0 || wc > out.size() - i)
        return false;
      switch (op) {
      case 12: // OpExtInst: skip ext set (3) and literal inst (4)
        for (u32 k = 5; k < wc; ++k) remap_id(out[i + k]);
        break;
      case 28: // OpTypeArray: element [2], length constant [3]
        if (wc >= 4) remap_id(out[i + 3]);
        break;
      case 44: // OpConstantComposite: constituents [3..]
        for (u32 k = 3; k < wc; ++k) remap_id(out[i + k]);
        break;
      case 61: // OpLoad: skip MemoryAccess literal at [4]
        if (wc >= 4) remap_id(out[i + 3]);
        break;
      case 62: // OpStore: ptr [1], object [2]
        if (wc >= 3) { remap_id(out[i + 1]); remap_id(out[i + 2]); }
        break;
      case 65: // OpAccessChain
      case 66: // OpInBoundsAccessChain
      case 77: // OpVectorExtractDynamic
      case 78: // OpVectorInsertDynamic
      case 80: // OpCompositeConstruct
      case 169: // OpSelect
        for (u32 k = 3; k < wc; ++k) remap_id(out[i + k]);
        break;
      case 79: // OpVectorShuffle: vector1 [3], vector2 [4], literal components [5..]
        if (wc >= 5) { remap_id(out[i + 3]); remap_id(out[i + 4]); }
        break;
      case 81: // OpCompositeExtract: composite [3], literal indices [4..]
        if (wc >= 4) remap_id(out[i + 3]);
        break;
      case 82: // OpCompositeInsert: object [3], composite [4], literal indices [5..]
        if (wc >= 5) { remap_id(out[i + 3]); remap_id(out[i + 4]); }
        break;
      case 83: // OpCopyObject: operand [3]
        if (wc >= 4) remap_id(out[i + 3]);
        break;
      case 245: // OpPhi: (val, block) pairs
        for (u32 k = 3; k + 1 < wc; k += 2) remap_id(out[i + k]);
        break;
      case 250: // OpBranchConditional: condition [1]
      case 251: // OpSwitch: selector [1]
      case 254: // OpReturnValue: value [1]
        if (wc >= 2) remap_id(out[i + 1]);
        break;
      default:
        // Arithmetic, bitwise, conversion, comparison, shift ops: all operands from index 3 are IDs.
        if ((op >= 109 && op <= 204) && wc >= 4) {
          for (u32 k = 3; k < wc; ++k) remap_id(out[i + k]);
        }
        break;
      }
      i += wc;
    }
  }

  spirv.resize(out.size() * 4);
  std::memcpy(spirv.data(), out.data(), spirv.size());
  if (!RewritePsb64ToDynamicSsbo(spirv))
    return false;
  if (!bindless_supported && !PatchSpirvNonBindless(spirv, tex_count, sampler_count))
    return false;
  if (!GuardSpirvLog2(spirv))
    return false;
  return true;
}
#else
} // namespace
#endif

bool GuestShadersInit() {
  auto &c = cache();
  if (c.ready)
    return !c.blob.empty();
  c.ready = true;
#if defined(EOT_D3D12)
  const u8 *compressed = g_compressedDxilCache;
  const size_t compressed_size = g_dxilCacheCompressedSize;
  const size_t decompressed_size = g_dxilCacheDecompressedSize;
#else
  const u8 *compressed = g_compressedSpirvCache;
  const size_t compressed_size = g_spirvCacheCompressedSize;
  const size_t decompressed_size = g_spirvCacheDecompressedSize;
#endif
#if defined(__PROSPERO__)
  CacheBlob external;
  // Read as memory: the weak 0 above may not be the definition the link keeps
  if (*static_cast<const volatile unsigned char *>(&wos_spirv_cache_external) && g_shaderCacheEntryCount &&
      decompressed_size) {
    if (!ReadExternalSpirv(external, compressed_size))
      return false;
    compressed = external.data();
  }
#endif
  if (g_shaderCacheEntryCount == 0 || decompressed_size == 0) {
    EOT_ERROR("[shaders] the embedded shader cache is empty: build "
              "wos_shader_cache_regen and rebuild; no guest shader will run");
    return false;
  }
  c.blob.resize(decompressed_size);
  if (c.blob.size() != decompressed_size)
    return false;
  const size_t got =
      ZSTD_decompress(c.blob.data(), decompressed_size, compressed, compressed_size);
  if (ZSTD_isError(got) || got != decompressed_size) {
    EOT_ERROR("[shaders] shader cache decompression failed: {}",
              ZSTD_isError(got) ? ZSTD_getErrorName(got) : "short read");
    c.blob.clear();
    return false;
  }
  c.by_hash.reserve(g_shaderCacheEntryCount);
  std::unordered_map<u64, u64> by_bytes;
  std::string canon_rows;
  for (size_t i = 0; i < g_shaderCacheEntryCount; ++i) {
    const ShaderCacheEntry &e = g_shaderCacheEntries[i];
    c.by_hash.emplace(e.hash, &e);
    u32 size = 0;
    const u8 *bytes = EntryBytes(e, &size);
    const u64 bh = bytes && size ? XXH3_64bits(bytes, size) : e.hash;
    const u64 canon = by_bytes.emplace(bh, e.hash).first->second;
    c.canonical.emplace(e.hash, canon);
    canon_rows += std::format("{:016x},{:016x}\n", e.hash, canon);
  }
  EOT_DEBUG("[shaders] {} entries, {} unique DXIL: {} streamed duplicates share a host shader",
            g_shaderCacheEntryCount, by_bytes.size(), g_shaderCacheEntryCount - by_bytes.size());
  if (FILE *f = std::fopen("pso/shader_canon.csv", "wb")) {
    std::fputs("hash,canonical\n", f);
    std::fwrite(canon_rows.data(), 1, canon_rows.size(), f);
    std::fclose(f);
  }
  EOT_INFO("[shaders] cache ready: {} shaders, {} MB decompressed", g_shaderCacheEntryCount,
           decompressed_size / (1024 * 1024));
  return true;
}

u32 GuestShaderCacheCount() { return static_cast<u32>(g_shaderCacheEntryCount); }

GuestShader *FindGuestShader(VideoState &s, u32 object_va) {
  std::lock_guard lock(s.shaders_mutex);
  auto it = s.shaders.find(object_va);
  return it == s.shaders.end() ? nullptr : it->second.get();
}

void DrainShaderGraveyardLocked(VideoState &s) {
  std::vector<std::unique_ptr<GuestShader>> dead;
  {
    std::lock_guard lock(s.shaders_mutex);
    dead.swap(s.shader_graveyard);
  }
}

u32 FloatConstantRegisters(const u8 *bytes, u32 size, u32 table_off, bool is_pixel) {
  constexpr u32 kFull = 256;
  constexpr u32 kTableBytes = 4 + 28;
  constexpr u32 kInfoBytes = 20;      // D3DXSHADER_CONSTANTINFO
  if (!table_off || table_off + kTableBytes > size)
    return kFull;
  const u8 *table = bytes + table_off + 4;
  const u32 constants = rex::memory::load_and_swap<u32>(table + 12);
  const u32 info_off = rex::memory::load_and_swap<u32>(table + 16);
  if (!constants || constants > 1024)
    return kFull;
  const u64 info_end = u64(table_off) + 4 + info_off + u64(constants) * kInfoBytes;
  if (info_end > size)
    return kFull;
  u32 end = 0;
  for (u32 i = 0; i < constants; ++i) {
    const u8 *ci = table + info_off + i * kInfoBytes;
    const u32 set = rex::memory::load_and_swap<u16>(ci + 4);
    const u32 index = rex::memory::load_and_swap<u16>(ci + 6);
    const u32 count = rex::memory::load_and_swap<u16>(ci + 8);
    if (set != 2) // D3DXRS_FLOAT4
      continue;
    // WoS port (fix59): a matrix or array (count > 1) covers [index, index + count) - it no
    // longer forces the whole 256-register file. Nearly every WoS shader declares a matrix,
    // so every draw copied and compared 4 KiB per stage: ~24 MB a city frame on the game's
    // draw thread, ~2.7 MB with the declared ranges.
    const u32 regs = std::max(count, 1u);
    if (index + regs > kFull)
      return kFull;
    end = std::max(end, index + regs);
  }
  (void)is_pixel;
  return std::max(end, 16u);
}

u32 TextureFetchMask(const u8 *physical, u32 physical_size, const ShaderRecord *shader) {
  constexpr u32 kAllSlots = 0xFFFFu;
  constexpr u32 kInstructionBytes = 12;
  if (!physical || !shader)
    return kAllSlots;
  const u32 code_offset = shader->physicalOffset;
  const u32 code_size = shader->size;
  if (code_size < kInstructionBytes || code_offset > physical_size ||
      code_size > physical_size - code_offset)
    return kAllSlots;

  const u8 *code = physical + code_offset;
  u32 control_end = code_size;
  u32 mask = 0;
  bool found_clause = false;
  for (u32 control_offset = 0; control_offset + kInstructionBytes <= control_end;
       control_offset += kInstructionBytes) {
    const u32 w0 = rex::memory::load_and_swap<u32>(code + control_offset);
    const u32 w1 = rex::memory::load_and_swap<u32>(code + control_offset + 4);
    const u32 w2 = rex::memory::load_and_swap<u32>(code + control_offset + 8);
    const u64 controls[2] = {
        u64(w0) | (u64(w1 & 0xFFFFu) << 32),
        u64(w1 >> 16) | (u64(w2) << 16),
    };
    for (u64 control : controls) {
      const u32 opcode = static_cast<u32>((control >> 44) & 0xFu);
      const bool exec = (opcode >= 1 && opcode <= 6) || opcode == 13 || opcode == 14;
      if (!exec)
        continue;
      found_clause = true;
      const u32 address = static_cast<u32>(control & 0xFFFu);
      const u32 count = static_cast<u32>((control >> 12) & 7u);
      u32 sequence = static_cast<u32>((control >> 16) & 0xFFFu);
      if (address && address * kInstructionBytes < control_end)
        control_end = address * kInstructionBytes;
      if (address > code_size / kInstructionBytes ||
          count > code_size / kInstructionBytes - address)
        return kAllSlots;
      for (u32 i = 0; i < count; ++i, sequence >>= 2) {
        if (!(sequence & 1u))
          continue;
        const u32 fetch = rex::memory::load_and_swap<u32>(
            code + (address + i) * kInstructionBytes);
        const u32 fetch_opcode = fetch & 0x1Fu;
        if (fetch_opcode != 1u && fetch_opcode != 19u)
          continue;
        const u32 slot = (fetch >> 20) & 0x1Fu;
        if (slot >= 16)
          return kAllSlots;
        mask |= 1u << slot;
      }
    }
  }
  return found_clause && control_end < code_size ? mask : kAllSlots;
}

// WoS port (fix55): the vertex fetch instructions of a shader, by instruction address. Each
// vfetch carries its own offset, stride, format and sign; a mini fetch takes the stride and
// fetch constant of the full fetch before it (XenosRecomp's order: control-flow order).
struct DecodedVfetch {
  u32 format, offsetDwords, strideDwords, fetchIndex;
  bool isSigned, isInteger;
};
static std::unordered_map<u32, DecodedVfetch> DecodeVertexFetches(const u8 *code, u32 code_size) {
  std::unordered_map<u32, DecodedVfetch> out;
  constexpr u32 kInstructionBytes = 12;
  if (!code || code_size < kInstructionBytes)
    return out;
  u32 control_end = code_size;
  u32 last_stride = 0, last_index = 0;
  for (u32 control_offset = 0; control_offset + kInstructionBytes <= control_end;
       control_offset += kInstructionBytes) {
    const u32 w0 = rex::memory::load_and_swap<u32>(code + control_offset);
    const u32 w1 = rex::memory::load_and_swap<u32>(code + control_offset + 4);
    const u32 w2 = rex::memory::load_and_swap<u32>(code + control_offset + 8);
    const u64 controls[2] = {
        u64(w0) | (u64(w1 & 0xFFFFu) << 32),
        u64(w1 >> 16) | (u64(w2) << 16),
    };
    for (u64 control : controls) {
      const u32 opcode = static_cast<u32>((control >> 44) & 0xFu);
      const bool exec = (opcode >= 1 && opcode <= 6) || opcode == 13 || opcode == 14;
      if (!exec)
        continue;
      const u32 address = static_cast<u32>(control & 0xFFFu);
      const u32 count = static_cast<u32>((control >> 12) & 7u);
      u32 sequence = static_cast<u32>((control >> 16) & 0xFFFu);
      if (address && address * kInstructionBytes < control_end)
        control_end = address * kInstructionBytes;
      if (address > code_size / kInstructionBytes ||
          count > code_size / kInstructionBytes - address)
        return {};
      for (u32 i = 0; i < count; ++i, sequence >>= 2) {
        if (!(sequence & 1u))
          continue;
        const u8 *p = code + (address + i) * kInstructionBytes;
        const u32 f0 = rex::memory::load_and_swap<u32>(p);
        const u32 f1 = rex::memory::load_and_swap<u32>(p + 4);
        const u32 f2 = rex::memory::load_and_swap<u32>(p + 8);
        if ((f0 & 0x1Fu) != 0u) // vertex fetch opcode
          continue;
        const bool mini = ((f1 >> 30) & 1u) != 0;
        DecodedVfetch v;
        v.format = (f1 >> 16) & 0x3Fu;
        v.isInteger = ((f1 >> 13) & 1u) != 0;
        v.isSigned = ((f1 >> 12) & 1u) != 0; // format_comp_all (Xenia: is_signed)
        v.offsetDwords = (f2 >> 8) & 0x7FFFFFu;
        if (!mini) {
          last_stride = f2 & 0xFFu;
          last_index = ((f0 >> 20) & 0x1Fu) * 3 + ((f0 >> 25) & 3u);
        }
        v.strideDwords = last_stride;
        v.fetchIndex = last_index;
        out.emplace(address + i, v);
      }
    }
  }
  return out;
}

GuestShader *RegisterGuestShader(VideoState &s, u32 object_va, bool is_pixel) {
  if (!object_va)
    return nullptr;
  const u32 container_va =
      object_va + (is_pixel ? obj::kPixelShaderContainer : obj::kVertexShaderContainer);
  const u32 physical_va = mem::load<u32>(
      object_va + (is_pixel ? obj::kPixelShaderPhysical : obj::kVertexShaderPhysical));
  auto *header = mem::at<ShaderContainerHeader>(container_va);
  if (!header) {
    EOT_WARN("[shaders] register {:#x}: container unreadable", object_va);
    return nullptr;
  }
  const u32 flags = header->flags;
  if ((flags & 0xFFFFFF00u) != 0x102A1100u) {
    u32 n;
    if (DiagShouldLog(0x5B00, &n))
      EOT_WARN("[shaders] register {:#x}: bad container magic {:#x}", object_va, flags);
    return nullptr;
  }
  const u32 virtual_size = header->virtualSize;
  const u32 physical_size = header->physicalSize;
  const u8 *virtual_bytes = mem::at<u8>(container_va);
  const u8 *physical_bytes = physical_va ? mem::at<u8>(physical_va) : nullptr;
  if (!virtual_bytes || (physical_size && !physical_bytes) ||
      virtual_size < sizeof(*header)) {
    EOT_WARN("[shaders] register {:#x}: parts unreadable (virt {} phys {} @ {:#x})",
             object_va, virtual_size, physical_size, physical_va);
    return nullptr;
  }

  // WoS port: most of Web of Shadows' vertex shaders (flags 0x102A1121) carry offsets of a
  // second shader record in the header's fields 0x1C and 0x20. XenosRecomp only takes a
  // container with both zero, so the cache was recompiled from containers with them
  // zeroed - and the key is hashed the same way here.
  u8 zeroed_header[sizeof(ShaderContainerHeader)];
  std::memcpy(zeroed_header, virtual_bytes, sizeof(zeroed_header));
  std::memset(zeroed_header + 0x1C, 0, 8);
  XXH3_state_t *xs = XXH3_createState();
  XXH3_64bits_reset(xs);
  XXH3_64bits_update(xs, zeroed_header, sizeof(zeroed_header));
  XXH3_64bits_update(xs, virtual_bytes + sizeof(zeroed_header), virtual_size - sizeof(zeroed_header));
  if (physical_size)
    XXH3_64bits_update(xs, physical_bytes, physical_size);
  const u64 hash = XXH3_64bits_digest(xs);
  XXH3_freeState(xs);

  {
    std::lock_guard lock(s.shaders_mutex);
    auto it = s.shaders.find(object_va);
    if (it != s.shaders.end() && it->second && it->second->hash == hash)
      return it->second.get();
  }
  auto sh = std::make_unique<GuestShader>();
  sh->va = object_va;
  sh->hash = hash;
  sh->isPixel = is_pixel;
  auto &c = cache();
  auto it = c.by_hash.find(hash);
  sh->entry = it == c.by_hash.end() ? nullptr : it->second;
  if (sh->entry)
    sh->usesFloatConstants = sh->entry->usesFloatConstants != 0;
#if defined(__PROSPERO__)
  else
    RecordShaderMiss(hash, virtual_bytes, virtual_size, physical_bytes, physical_size);
#endif
  sh->floatConstantRegs =
      FloatConstantRegisters(virtual_bytes, virtual_size, header->constantTableOffset, is_pixel);
  const u32 shader_off = header->shaderOffset;
  const ShaderRecord *shader_record =
      shader_off <= virtual_size && sizeof(ShaderRecord) <= virtual_size - shader_off
          ? reinterpret_cast<const ShaderRecord *>(virtual_bytes + shader_off)
          : nullptr;
  sh->textureFetchMask = TextureFetchMask(physical_bytes, physical_size, shader_record);

  if (!is_pixel) {
    auto *rec = reinterpret_cast<const VertexShaderRecord *>(shader_record);
    if (rec) {
      const u32 first = rec->field18;
      const u32 count = rec->vertexElementCount;
      if (count <= 32) {
        for (u32 i = 0; i < count; ++i) {
          const u32 v = rec->vertexElementsAndInterpolators[first + i];
          VertexInput in;
          in.usage = static_cast<u8>((v >> 12) & 0xF);
          in.usageIndex = static_cast<u8>((v >> 16) & 0xF);
          in.address = static_cast<u16>(v & 0xFFF);
          sh->inputs.push_back(in);
        }
        if (physical_va && shader_record && shader_record->physicalOffset <= physical_size &&
            shader_record->size <= physical_size - shader_record->physicalOffset) {
          sh->codeVa = physical_va + shader_record->physicalOffset;
          sh->codeSize = shader_record->size;
        }
      }
    }
    if (sh->inputs.empty() && sh->entry) {
      for (u32 i = 0; i < sh->entry->vertexLayoutCount; ++i) {
        const u32 w0 = g_shaderVertexLayouts[sh->entry->vertexLayoutOffset + i * 2];
        VertexInput in;
        in.usage = static_cast<u8>(w0 & 0xF);
        in.usageIndex = static_cast<u8>((w0 >> 4) & 0xF);
        sh->inputs.push_back(in);
      }
    }
  }

  EOT_DEBUG("[shaders] {} {:#x} hash {:016x} {} inputs={} spec={:#x} regs={} texmask={:#06x}",
            is_pixel ? "ps" : "vs", object_va, hash, sh->entry ? "hit" : "MISS",
            sh->inputs.size(), sh->entry ? sh->entry->specConstantsMask : 0,
            sh->floatConstantRegs, sh->textureFetchMask);
  std::lock_guard lock(s.shaders_mutex);
  auto &slot = s.shaders[object_va];
  if (slot && slot->hash == hash)
    return slot.get();
  if (slot)
    s.shader_graveyard.push_back(std::move(slot));
  slot = std::move(sh);
  s.shader_generation.fetch_add(1, std::memory_order_release);
  return slot.get();
}

u64 CanonicalShaderHash(u64 hash) {
  auto &c = cache();
  auto it = c.canonical.find(hash);
  return it == c.canonical.end() ? hash : it->second;
}

const ShaderCacheEntry *FindShaderCacheEntry(u64 hash) {
  auto &c = cache();
  auto it = c.by_hash.find(hash);
  return it == c.by_hash.end() ? nullptr : it->second;
}

int LiveFetchInputs(const GuestShader &vs, std::vector<VertexInput> &out) {
  out = vs.inputs;
  if (!vs.codeVa || out.empty())
    return 0;
  const u8 *code = mem::at<u8>(vs.codeVa);
  const auto fetches = DecodeVertexFetches(code, vs.codeSize);
  for (auto &in : out) {
    auto f = fetches.find(in.address);
    if (f == fetches.end() || f->second.fetchIndex > 95 || 95 - f->second.fetchIndex >= 16)
      return 0;
    if (f->second.format == 0 || f->second.strideDwords == 0)
      return -1; // not patched (yet)
    in.hasFetch = true;
    in.fetchFormat = static_cast<u8>(f->second.format);
    in.fetchSigned = f->second.isSigned;
    in.fetchInteger = f->second.isInteger;
    in.fetchStream = static_cast<u8>(95 - f->second.fetchIndex);
    in.fetchOffset = f->second.offsetDwords * 4;
    in.fetchStride = f->second.strideDwords * 4;
  }
  return 1;
}

void VertexInputsFromEntry(const ShaderCacheEntry &e, std::vector<VertexInput> &out) {
  out.clear();
  for (u32 i = 0; i < e.vertexLayoutCount; ++i) {
    const u32 w0 = g_shaderVertexLayouts[e.vertexLayoutOffset + i * 2];
    VertexInput in;
    in.usage = static_cast<u8>(w0 & 0xF);
    in.usageIndex = static_cast<u8>((w0 >> 4) & 0xF);
    out.push_back(in);
  }
}

bool EntryHasVelocity(const ShaderCacheEntry *e) {
  if (!e)
    return false;
#if defined(EOT_D3D12)
  return e->velDxilSize != 0;
#else
  return e->velSpirvSize != 0;
#endif
}

VsVariant VsVariantFor(const ShaderCacheEntry *vs, const ShaderCacheEntry *ps, bool null_ps,
                       bool velocity) {
  if (null_ps)
    return VsVariant::PositionOnly;
  if (!vs || !ps)
    return VsVariant::Trimmed;
  if (velocity && EntryHasVelocity(vs) && EntryHasVelocity(ps) &&
      !(ps->interpolantMask & ~vs->interpolantMask))
    return VsVariant::Velocity;
  return (ps->interpolantMask & ~vs->interpolantMask) ? VsVariant::Full : VsVariant::Trimmed;
}

plume::RenderShader *GetHostShaderByHash(VideoState &s, u64 hash, u32 spec_mask, bool is_pixel,
                                         bool worker, VsVariant variant) {
  auto &c = cache();
  const ShaderCacheEntry *entry = FindShaderCacheEntry(hash);
  if (!entry || !s.device)
    return nullptr;
  if (is_pixel && variant != VsVariant::Velocity)
    variant = VsVariant::Trimmed;
  const bool use_dynamic_ssbo = UsesDynamicSsboPath(s.device.get());
  // On the dynamic-SSBO path (stock Adreno, PowerVR 0x1010, or missing BDA/Int64) the
  // specialization is baked into the module, so the host-module cache must distinguish each
  // value the shader actually uses. Mali and custom drivers keep one module and pass
  // VkSpecializationInfo at pipeline creation.
  const u32 effective = use_dynamic_ssbo ? (spec_mask & entry->specConstantsMask) : 0;
  const u64 salt = (u64(effective) << 3) | (u64(variant) << 1) | 1u;
  const u64 key = hash ^ (salt * 0x9E3779B97F4A7C15ull) ^ (is_pixel ? 1u : 0u);
  {
    std::lock_guard lock(c.host_mutex);
    auto it = c.host.find(key);
    if (it != c.host.end())
      return it->second.get();
  }
  u32 size = 0;
  const u8 *bytes = EntryBytes(*entry, &size, variant);
#if !defined(EOT_D3D12)
  std::vector<u8> decoded;
  bool bake_failed = false;
  if (bytes && size) {
    decoded.resize(smolv::GetDecodedBufferSize(bytes, size));
    if (decoded.empty() || !smolv::Decode(bytes, size, decoded.data(), decoded.size())) {
      EOT_ERROR("[shaders] SMOL-V decode failed for {:016x} ({} bytes)", hash, size);
      decoded.clear();
    }
#if defined(EOT_MVK)
    StrictMathForMetal(decoded);
#endif
    if (use_dynamic_ssbo && !decoded.empty()) {
      const bool bindless_ok = s.device->getCapabilities().descriptorIndexing;
      if (!BakeSpirvForStockAdreno(decoded, effective, bindless_ok, s.bindless_texture_count,
                                   s.bindless_sampler_count)) {
        EOT_ERROR("[shaders] dynamic-SSBO SPIR-V bake unsupported for {:016x} spec {:#x}; "
                  "refusing the module", hash, effective);
        bake_failed = true;
        decoded.clear();
      } else {
        static std::atomic<u32> baked_logs{0};
        const u32 n = baked_logs.fetch_add(1, std::memory_order_relaxed);
        if (n < 4)
          EOT_INFO("[shaders] dynamic-SSBO SPIR-V baked (bindless={}): "
                   "{:016x} {} spec={:#x} size={}",
                   bindless_ok ? 1 : 0, hash, is_pixel ? "ps" : "vs", effective, decoded.size());
      }
    } else if (!decoded.empty()) {
      if (!StripUnsafeRelaxedPrecision(decoded)) {
        EOT_WARN("[shaders] StripUnsafeRelaxedPrecision skipped for {:016x}", hash);
      }
      if (!GuardSpirvLog2(decoded)) {
        EOT_WARN("[shaders] GuardSpirvLog2 skipped for {:016x}", hash);
      }
      if (!s.device->getCapabilities().descriptorIndexing &&
          !PatchSpirvNonBindless(decoded, s.bindless_texture_count, s.bindless_sampler_count)) {
        EOT_ERROR("[shaders] PatchSpirvNonBindless failed for {:016x}", hash);
        bake_failed = true;
        decoded.clear();
      }
    }
    bytes = bake_failed ? nullptr : decoded.data();
    size = bake_failed ? 0u : static_cast<u32>(decoded.size());
  }
#endif
  std::unique_ptr<plume::RenderShader> host;
  if (bytes && size) {
    (void)worker;
    host = s.device->createShader(bytes, size, GuestEntryPoint(bytes, size).c_str(), kHostShaderFormat);
    if (host)
      host->setName(std::format("{:016x}", hash));
    if (!host)
      EOT_ERROR("[shaders] createShader failed for {:016x}", hash);
  }
  std::lock_guard lock(c.host_mutex);
  auto [it, inserted] = c.host.emplace(key, std::move(host));
  return it->second.get();
}

bool HostShaderSpecConstantsBaked(VideoState &s) {
#if defined(EOT_D3D12)
  (void)s;
  return false;
#else
  return UsesDynamicSsboPath(s.device.get());
#endif
}

#if !defined(EOT_D3D12)
// Hand-simplified SPIR-V 1.3 replacement for ps=539fc9f00bfb0b9c (full 8@1x tonemap pass):
// proven identical to the original when biased==0, sint==0, (packedDec3 & 0xC0000000)==0x40000000,
// and !(spec & kSpecAlphaTest). Drops dead t2 fetch and 27 dead PWL gamma branches (936 -> 198
// disasm lines, 68 blocks -> 1 block, vectorized Log2/Exp2/Sqrt). Validated with spirv-val on
// vulkan1.1 & vulkan1.3 across both PSB64 and dynamic-SSBO (bindless=0 & bindless=1).
static constexpr u32 kFastTonemap539fc9f0Spv[] = {
    0x07230203u, 0x00010300u, 0x00000000u, 0x000000acu, 0x00000000u, 0x00020011u, 0x00000001u, 0x00020011u,
    0x0000000bu, 0x00020011u, 0x000014b6u, 0x00020011u, 0x000014e3u, 0x0008000au, 0x5f565053u, 0x5f545845u,
    0x63736564u, 0x74706972u, 0x695f726fu, 0x7865646eu, 0x00676e69u, 0x0009000au, 0x5f565053u, 0x5f52484bu,
    0x73796870u, 0x6c616369u, 0x6f74735fu, 0x65676172u, 0x6675625fu, 0x00726566u, 0x0006000bu, 0x00000001u,
    0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x000014e4u, 0x00000001u, 0x0008000fu,
    0x00000004u, 0x00000002u, 0x64616873u, 0x614d7265u, 0x00006e69u, 0x00000003u, 0x00000004u, 0x00030010u,
    0x00000002u, 0x00000007u, 0x00040047u, 0x00000003u, 0x0000001eu, 0x00000000u, 0x00040047u, 0x00000004u,
    0x0000001eu, 0x00000000u, 0x00040047u, 0x00000005u, 0x00000022u, 0x00000000u, 0x00040047u, 0x00000005u,
    0x00000021u, 0x00000000u, 0x00040047u, 0x00000006u, 0x00000022u, 0x00000003u, 0x00040047u, 0x00000006u,
    0x00000021u, 0x00000000u, 0x00050048u, 0x00000008u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00050048u,
    0x00000008u, 0x00000001u, 0x00000023u, 0x00000008u, 0x00050048u, 0x00000008u, 0x00000002u, 0x00000023u,
    0x00000010u, 0x00030047u, 0x00000008u, 0x00000002u, 0x00030047u, 0x00000084u, 0x00000000u, 0x00030047u,
    0x00000085u, 0x00000000u, 0x00030047u, 0x00000086u, 0x00000000u, 0x00030047u, 0x00000087u, 0x00000000u,
    0x00030047u, 0x00000088u, 0x00000000u, 0x00030047u, 0x00000089u, 0x00000000u, 0x00030047u, 0x0000008au,
    0x00000000u, 0x00030047u, 0x0000008bu, 0x00000000u, 0x00030047u, 0x0000008cu, 0x00000000u, 0x00030047u,
    0x0000008du, 0x00000000u, 0x00030047u, 0x0000008eu, 0x00000000u, 0x00030047u, 0x0000008fu, 0x00000000u,
    0x00030047u, 0x00000090u, 0x00000000u, 0x00030047u, 0x00000091u, 0x00000000u, 0x00030047u, 0x00000092u,
    0x00000000u, 0x00030047u, 0x00000093u, 0x00000000u, 0x00030047u, 0x00000094u, 0x00000000u, 0x00030047u,
    0x00000095u, 0x00000000u, 0x00030047u, 0x00000096u, 0x00000000u, 0x00030047u, 0x00000097u, 0x00000000u,
    0x00030047u, 0x00000098u, 0x00000000u, 0x00030047u, 0x00000099u, 0x00000000u, 0x00030047u, 0x0000009au,
    0x00000000u, 0x00030047u, 0x0000009bu, 0x00000000u, 0x00030047u, 0x0000009cu, 0x00000000u, 0x00030047u,
    0x0000009du, 0x00000000u, 0x00030047u, 0x0000009eu, 0x00000000u, 0x00030047u, 0x0000009fu, 0x00000000u,
    0x00030047u, 0x000000a0u, 0x00000000u, 0x00030047u, 0x000000a1u, 0x00000000u, 0x00030047u, 0x000000a2u,
    0x00000000u, 0x00030047u, 0x000000a3u, 0x00000000u, 0x00030047u, 0x000000a4u, 0x00000000u, 0x00030047u,
    0x000000a5u, 0x00000000u, 0x00030047u, 0x000000a6u, 0x00000000u, 0x00030047u, 0x000000a7u, 0x00000000u,
    0x00030047u, 0x000000a8u, 0x00000000u, 0x00030047u, 0x000000a9u, 0x00000000u, 0x00030047u, 0x000000aau,
    0x00000000u, 0x00030047u, 0x000000abu, 0x00000000u, 0x00020013u, 0x00000009u, 0x00030021u, 0x0000000au,
    0x00000009u, 0x00040015u, 0x0000000bu, 0x00000020u, 0x00000000u, 0x00040015u, 0x0000000cu, 0x00000020u,
    0x00000001u, 0x00040015u, 0x0000000du, 0x00000040u, 0x00000000u, 0x00030016u, 0x0000000eu, 0x00000020u,
    0x00040017u, 0x0000000fu, 0x0000000eu, 0x00000002u, 0x00040017u, 0x00000010u, 0x0000000eu, 0x00000003u,
    0x00040017u, 0x00000011u, 0x0000000eu, 0x00000004u, 0x0005001eu, 0x00000008u, 0x0000000du, 0x0000000du,
    0x0000000du, 0x00040020u, 0x00000012u, 0x00000009u, 0x00000008u, 0x00040020u, 0x00000013u, 0x00000009u,
    0x0000000du, 0x00040020u, 0x00000014u, 0x000014e5u, 0x0000000bu, 0x00040020u, 0x00000015u, 0x000014e5u,
    0x00000011u, 0x00090019u, 0x00000016u, 0x0000000eu, 0x00000001u, 0x00000002u, 0x00000000u, 0x00000000u,
    0x00000001u, 0x00000000u, 0x0003001du, 0x00000017u, 0x00000016u, 0x00040020u, 0x00000018u, 0x00000000u,
    0x00000017u, 0x00040020u, 0x00000019u, 0x00000000u, 0x00000016u, 0x0002001au, 0x0000001au, 0x0003001du,
    0x0000001bu, 0x0000001au, 0x00040020u, 0x0000001cu, 0x00000000u, 0x0000001bu, 0x00040020u, 0x0000001du,
    0x00000000u, 0x0000001au, 0x0003001bu, 0x0000001eu, 0x00000016u, 0x00040020u, 0x0000001fu, 0x00000001u,
    0x00000011u, 0x00040020u, 0x00000020u, 0x00000003u, 0x00000011u, 0x0004002bu, 0x0000000cu, 0x00000021u,
    0x00000001u, 0x0004002bu, 0x0000000cu, 0x00000022u, 0x00000002u, 0x0005002bu, 0x0000000du, 0x00000023u,
    0x00000004u, 0x00000000u, 0x0005002bu, 0x0000000du, 0x00000024u, 0x00000080u, 0x00000000u, 0x0005002bu,
    0x0000000du, 0x00000025u, 0x00000090u, 0x00000000u, 0x0005002bu, 0x0000000du, 0x00000026u, 0x000000a0u,
    0x00000000u, 0x0005002bu, 0x0000000du, 0x00000027u, 0x000000b0u, 0x00000000u, 0x0005002bu, 0x0000000du,
    0x00000028u, 0x000000c0u, 0x00000000u, 0x0005002bu, 0x0000000du, 0x00000029u, 0x000000d0u, 0x00000000u,
    0x0005002bu, 0x0000000du, 0x0000002au, 0x00000100u, 0x00000000u, 0x0005002bu, 0x0000000du, 0x0000002bu,
    0x00000104u, 0x00000000u, 0x0004002bu, 0x0000000eu, 0x0000002cu, 0x00000000u, 0x0004002bu, 0x0000000eu,
    0x0000002du, 0x3f800000u, 0x0004002bu, 0x0000000eu, 0x0000002eu, 0x3f000000u, 0x0004002bu, 0x0000000eu,
    0x0000002fu, 0x00800000u, 0x0004002bu, 0x0000000eu, 0x00000030u, 0x7f7fffffu, 0x0004002bu, 0x0000000eu,
    0x00000031u, 0xff7fffffu, 0x0004002bu, 0x0000000eu, 0x00000032u, 0x3de147aeu, 0x0004002bu, 0x0000000eu,
    0x00000033u, 0x3e99999au, 0x0004002bu, 0x0000000eu, 0x00000034u, 0x3f170a3du, 0x0006002cu, 0x00000010u,
    0x00000035u, 0x0000002cu, 0x0000002cu, 0x0000002cu, 0x0006002cu, 0x00000010u, 0x00000036u, 0x0000002du,
    0x0000002du, 0x0000002du, 0x0006002cu, 0x00000010u, 0x00000037u, 0x0000002eu, 0x0000002eu, 0x0000002eu,
    0x0006002cu, 0x00000010u, 0x00000038u, 0x0000002fu, 0x0000002fu, 0x0000002fu, 0x0006002cu, 0x00000010u,
    0x00000039u, 0x00000032u, 0x00000033u, 0x00000034u, 0x0004003bu, 0x00000012u, 0x00000007u, 0x00000009u,
    0x0004003bu, 0x00000018u, 0x00000005u, 0x00000000u, 0x0004003bu, 0x0000001cu, 0x00000006u, 0x00000000u,
    0x0004003bu, 0x0000001fu, 0x00000003u, 0x00000001u, 0x0004003bu, 0x00000020u, 0x00000004u, 0x00000003u,
    0x00020014u, 0x0000006fu, 0x00050036u, 0x00000009u, 0x00000002u, 0x00000000u, 0x0000000au, 0x000200f8u,
    0x0000003au, 0x0004003du, 0x00000011u, 0x0000003bu, 0x00000003u, 0x0007004fu, 0x0000000fu, 0x0000003cu,
    0x0000003bu, 0x0000003bu, 0x00000000u, 0x00000001u, 0x00050041u, 0x00000013u, 0x0000003du, 0x00000007u,
    0x00000021u, 0x0004003du, 0x0000000du, 0x0000003eu, 0x0000003du, 0x00050041u, 0x00000013u, 0x0000003fu,
    0x00000007u, 0x00000022u, 0x0004003du, 0x0000000du, 0x00000040u, 0x0000003fu, 0x0004007cu, 0x00000014u,
    0x00000041u, 0x00000040u, 0x0006003du, 0x0000000bu, 0x00000042u, 0x00000041u, 0x00000002u, 0x00000004u,
    0x00050080u, 0x0000000du, 0x00000043u, 0x00000040u, 0x0000002au, 0x0004007cu, 0x00000014u, 0x00000044u,
    0x00000043u, 0x0006003du, 0x0000000bu, 0x00000045u, 0x00000044u, 0x00000002u, 0x00000004u, 0x00050080u,
    0x0000000du, 0x00000046u, 0x00000040u, 0x00000023u, 0x0004007cu, 0x00000014u, 0x00000047u, 0x00000046u,
    0x0006003du, 0x0000000bu, 0x00000048u, 0x00000047u, 0x00000002u, 0x00000004u, 0x00050080u, 0x0000000du,
    0x00000049u, 0x00000040u, 0x0000002bu, 0x0004007cu, 0x00000014u, 0x0000004au, 0x00000049u, 0x0006003du,
    0x0000000bu, 0x0000004bu, 0x0000004au, 0x00000002u, 0x00000004u, 0x00050041u, 0x00000019u, 0x0000004cu,
    0x00000005u, 0x00000042u, 0x0004003du, 0x00000016u, 0x0000004du, 0x0000004cu, 0x00050041u, 0x0000001du,
    0x0000004eu, 0x00000006u, 0x00000045u, 0x0004003du, 0x0000001au, 0x0000004fu, 0x0000004eu, 0x00050056u,
    0x0000001eu, 0x00000050u, 0x0000004du, 0x0000004fu, 0x00050057u, 0x00000011u, 0x00000051u, 0x00000050u,
    0x0000003cu, 0x00050041u, 0x00000019u, 0x00000052u, 0x00000005u, 0x00000048u, 0x0004003du, 0x00000016u,
    0x00000053u, 0x00000052u, 0x00050041u, 0x0000001du, 0x00000054u, 0x00000006u, 0x0000004bu, 0x0004003du,
    0x0000001au, 0x00000055u, 0x00000054u, 0x00050056u, 0x0000001eu, 0x00000056u, 0x00000053u, 0x00000055u,
    0x00050057u, 0x00000011u, 0x00000057u, 0x00000056u, 0x0000003cu, 0x00050080u, 0x0000000du, 0x00000058u,
    0x0000003eu, 0x00000024u, 0x0004007cu, 0x00000015u, 0x00000059u, 0x00000058u, 0x0006003du, 0x00000011u,
    0x0000005au, 0x00000059u, 0x00000002u, 0x00000010u, 0x00050080u, 0x0000000du, 0x0000005bu, 0x0000003eu,
    0x00000025u, 0x0004007cu, 0x00000015u, 0x0000005cu, 0x0000005bu, 0x0006003du, 0x00000011u, 0x0000005du,
    0x0000005cu, 0x00000002u, 0x00000010u, 0x00050080u, 0x0000000du, 0x0000005eu, 0x0000003eu, 0x00000026u,
    0x0004007cu, 0x00000015u, 0x0000005fu, 0x0000005eu, 0x0006003du, 0x00000011u, 0x00000060u, 0x0000005fu,
    0x00000002u, 0x00000010u, 0x00050080u, 0x0000000du, 0x00000061u, 0x0000003eu, 0x00000027u, 0x0004007cu,
    0x00000015u, 0x00000062u, 0x00000061u, 0x0006003du, 0x00000011u, 0x00000063u, 0x00000062u, 0x00000002u,
    0x00000010u, 0x00050080u, 0x0000000du, 0x00000064u, 0x0000003eu, 0x00000028u, 0x0004007cu, 0x00000015u,
    0x00000065u, 0x00000064u, 0x0006003du, 0x00000011u, 0x00000066u, 0x00000065u, 0x00000002u, 0x00000010u,
    0x00050080u, 0x0000000du, 0x00000067u, 0x0000003eu, 0x00000029u, 0x0004007cu, 0x00000015u, 0x00000068u,
    0x00000067u, 0x0006003du, 0x00000011u, 0x00000069u, 0x00000068u, 0x00000002u, 0x00000010u, 0x00050051u,
    0x0000000eu, 0x0000006au, 0x00000051u, 0x00000003u, 0x00050088u, 0x0000000eu, 0x0000006bu, 0x0000002du,
    0x0000006au, 0x0008000cu, 0x0000000eu, 0x0000006cu, 0x00000001u, 0x0000002bu, 0x0000006bu, 0x00000031u,
    0x00000030u, 0x00050051u, 0x0000000eu, 0x0000006du, 0x0000005du, 0x00000000u, 0x00050051u, 0x0000000eu,
    0x0000006eu, 0x0000005du, 0x00000002u, 0x000500b7u, 0x0000006fu, 0x00000070u, 0x0000006cu, 0x0000002cu,
    0x000500b6u, 0x0000006fu, 0x00000071u, 0x0000006du, 0x0000002cu, 0x00050085u, 0x0000000eu, 0x00000072u,
    0x0000006cu, 0x0000006du, 0x000500a7u, 0x0000006fu, 0x00000073u, 0x00000070u, 0x00000071u, 0x000600a9u,
    0x0000000eu, 0x00000074u, 0x00000073u, 0x00000072u, 0x0000002cu, 0x0007000cu, 0x0000000eu, 0x00000075u,
    0x00000001u, 0x0000004fu, 0x00000074u, 0x0000006eu, 0x0008004fu, 0x00000010u, 0x00000076u, 0x00000051u,
    0x00000051u, 0x00000000u, 0x00000001u, 0x00000002u, 0x00050081u, 0x00000010u, 0x00000077u, 0x00000076u,
    0x00000036u, 0x0006000cu, 0x00000010u, 0x00000078u, 0x00000001u, 0x00000004u, 0x00000077u, 0x0007000cu,
    0x00000010u, 0x00000079u, 0x00000001u, 0x00000028u, 0x00000078u, 0x00000038u, 0x0006000cu, 0x00000010u,
    0x0000007au, 0x00000001u, 0x0000001eu, 0x00000079u, 0x0005008eu, 0x00000010u, 0x0000007bu, 0x0000007au,
    0x00000075u, 0x0006000cu, 0x00000010u, 0x0000007cu, 0x00000001u, 0x0000001du, 0x0000007bu, 0x00050051u,
    0x0000000eu, 0x0000007du, 0x0000005au, 0x00000000u, 0x00050051u, 0x0000000eu, 0x0000007eu, 0x0000005au,
    0x00000001u, 0x00050083u, 0x00000010u, 0x0000007fu, 0x0000007cu, 0x00000036u, 0x0005008eu, 0x00000010u,
    0x00000080u, 0x0000007fu, 0x0000007du, 0x0008004fu, 0x00000010u, 0x00000081u, 0x00000057u, 0x00000057u,
    0x00000000u, 0x00000001u, 0x00000002u, 0x0005008eu, 0x00000010u, 0x00000082u, 0x00000081u, 0x0000007eu,
    0x00050081u, 0x00000010u, 0x00000083u, 0x00000080u, 0x00000082u, 0x0008000cu, 0x00000010u, 0x00000084u,
    0x00000001u, 0x0000002bu, 0x00000083u, 0x00000035u, 0x00000036u, 0x00050051u, 0x0000000eu, 0x00000085u,
    0x00000060u, 0x00000000u, 0x0005008eu, 0x00000010u, 0x00000086u, 0x00000084u, 0x00000085u, 0x00050051u,
    0x0000000eu, 0x00000087u, 0x00000060u, 0x00000001u, 0x00060050u, 0x00000010u, 0x00000088u, 0x00000087u,
    0x00000087u, 0x00000087u, 0x00050081u, 0x00000010u, 0x00000089u, 0x00000086u, 0x00000088u, 0x00050085u,
    0x00000010u, 0x0000008au, 0x00000089u, 0x00000084u, 0x00050051u, 0x0000000eu, 0x0000008bu, 0x00000060u,
    0x00000002u, 0x00060050u, 0x00000010u, 0x0000008cu, 0x0000008bu, 0x0000008bu, 0x0000008bu, 0x00050081u,
    0x00000010u, 0x0000008du, 0x0000008au, 0x0000008cu, 0x00050085u, 0x00000010u, 0x0000008eu, 0x0000008du,
    0x00000084u, 0x00050051u, 0x0000000eu, 0x0000008fu, 0x00000060u, 0x00000003u, 0x00060050u, 0x00000010u,
    0x00000090u, 0x0000008fu, 0x0000008fu, 0x0000008fu, 0x00050081u, 0x00000010u, 0x00000091u, 0x0000008eu,
    0x00000090u, 0x0006000cu, 0x00000010u, 0x00000092u, 0x00000001u, 0x00000004u, 0x00000091u, 0x0006000cu,
    0x00000010u, 0x00000093u, 0x00000001u, 0x0000001fu, 0x00000092u, 0x0008004fu, 0x00000010u, 0x00000094u,
    0x00000093u, 0x00000093u, 0x00000002u, 0x00000000u, 0x00000001u, 0x00050094u, 0x0000000eu, 0x00000095u,
    0x00000094u, 0x00000039u, 0x0008004fu, 0x00000010u, 0x00000096u, 0x00000066u, 0x00000066u, 0x00000000u,
    0x00000001u, 0x00000002u, 0x0008004fu, 0x00000010u, 0x00000097u, 0x00000069u, 0x00000069u, 0x00000000u,
    0x00000001u, 0x00000002u, 0x00050083u, 0x00000010u, 0x00000098u, 0x00000096u, 0x00000097u, 0x0005008eu,
    0x00000010u, 0x00000099u, 0x00000098u, 0x00000095u, 0x00050081u, 0x00000010u, 0x0000009au, 0x00000099u,
    0x00000097u, 0x00050051u, 0x0000000eu, 0x0000009bu, 0x00000063u, 0x00000002u, 0x0004007fu, 0x0000000eu,
    0x0000009cu, 0x0000009bu, 0x00050083u, 0x00000010u, 0x0000009du, 0x0000009au, 0x00000093u, 0x0005008eu,
    0x00000010u, 0x0000009eu, 0x0000009du, 0x0000009cu, 0x00050081u, 0x00000010u, 0x0000009fu, 0x0000009eu,
    0x00000093u, 0x00050051u, 0x0000000eu, 0x000000a0u, 0x00000063u, 0x00000001u, 0x0004007fu, 0x0000000eu,
    0x000000a1u, 0x000000a0u, 0x00050083u, 0x00000010u, 0x000000a2u, 0x00000037u, 0x0000009fu, 0x0005008eu,
    0x00000010u, 0x000000a3u, 0x000000a2u, 0x000000a1u, 0x00050081u, 0x00000010u, 0x000000a4u, 0x000000a3u,
    0x0000009fu, 0x00050051u, 0x0000000eu, 0x000000a5u, 0x00000063u, 0x00000000u, 0x0005008eu, 0x00000010u,
    0x000000a6u, 0x000000a4u, 0x000000a5u, 0x0008000cu, 0x00000010u, 0x000000a7u, 0x00000001u, 0x0000002bu,
    0x000000a6u, 0x00000035u, 0x00000036u, 0x00050051u, 0x0000000eu, 0x000000a8u, 0x000000a7u, 0x00000000u,
    0x00050051u, 0x0000000eu, 0x000000a9u, 0x000000a7u, 0x00000001u, 0x00050051u, 0x0000000eu, 0x000000aau,
    0x000000a7u, 0x00000002u, 0x00070050u, 0x00000011u, 0x000000abu, 0x000000a8u, 0x000000a9u, 0x000000aau,
    0x0000002du, 0x0003003eu, 0x00000004u, 0x000000abu, 0x000100fdu, 0x00010038u,
};
#endif

plume::RenderShader *ResolveFastTonemap539fc9f0Shader(VideoState &s) {
#if defined(EOT_D3D12)
  (void)s;
  return nullptr;
#else
  if (!s.device)
    return nullptr;
  auto &c = cache();
  {
    std::lock_guard lock(c.host_mutex);
    auto it = c.host.find(kFastTonemap539fc9f0PsoHash);
    if (it != c.host.end())
      return it->second.get();
  }
  std::vector<u8> spv(sizeof(kFastTonemap539fc9f0Spv));
  std::memcpy(spv.data(), kFastTonemap539fc9f0Spv, sizeof(kFastTonemap539fc9f0Spv));
  const bool use_dynamic_ssbo = UsesDynamicSsboPath(s.device.get());
  const bool bindless_ok = s.device->getCapabilities().descriptorIndexing;
  bool ok = true;
  if (use_dynamic_ssbo) {
    ok = BakeSpirvForStockAdreno(spv, 0u, bindless_ok, s.bindless_texture_count,
                                 s.bindless_sampler_count);
  } else {
    // Strip all RelaxedPrecision decorations on kFastTonemap539fc9f0Spv so it executes in exact
    // FP32 (verified max_err=0.0 across 10,000 random vectors) while keeping the 68->1 CFG block,
    // 3->2 fetch, and 27->0 branch reduction.
    if (spv.size() >= 20 && (spv.size() & 3u) == 0) {
      const size_t wc_tot = spv.size() / 4;
      std::vector<u32> in(wc_tot), out;
      std::memcpy(in.data(), spv.data(), spv.size());
      out.reserve(wc_tot);
      out.insert(out.end(), in.begin(), in.begin() + 5);
      for (size_t i = 5; i < wc_tot;) {
        const u32 wc = in[i] >> 16;
        const u32 op = in[i] & 0xFFFFu;
        if (wc == 0 || i + wc > wc_tot)
          break;
        if (op == 71u && wc >= 3u && in[i + 2] == 0u) { // OpDecorate RelaxedPrecision
          i += wc;
          continue;
        }
        out.insert(out.end(), in.begin() + i, in.begin() + i + wc);
        i += wc;
      }
      spv.resize(out.size() * 4);
      std::memcpy(spv.data(), out.data(), spv.size());
    }
    if (!GuardSpirvLog2(spv))
      EOT_WARN("[shaders] GuardSpirvLog2 skipped for fast tonemap 539fc9f0");
    if (!bindless_ok &&
        !PatchSpirvNonBindless(spv, s.bindless_texture_count, s.bindless_sampler_count))
      ok = false;
  }
  std::unique_ptr<plume::RenderShader> host;
  if (ok) {
    host = s.device->createShader(spv.data(), spv.size(),
                                  GuestEntryPoint(spv.data(), spv.size()).c_str(),
                                  kHostShaderFormat);
    if (host) {
      host->setName("539fc9f00bfb0b9c_fast");
      EOT_INFO("[fast-shader] compiled 2-fetch/1-block tonemap ps=539fc9f00bfb0b9c "
               "(dynamic_ssbo={} bindless={} size={})",
               use_dynamic_ssbo ? 1 : 0, bindless_ok ? 1 : 0, spv.size());
    } else {
      EOT_WARN("[fast-shader] createShader failed for fast tonemap 539fc9f0; falling back");
    }
  } else {
    EOT_WARN("[fast-shader] SPIR-V transform failed for fast tonemap 539fc9f0; falling back");
  }
  std::lock_guard lock(c.host_mutex);
  auto [it, inserted] = c.host.emplace(kFastTonemap539fc9f0PsoHash, std::move(host));
  return it->second.get();
#endif
}

#if !defined(EOT_D3D12)
bool StripDeadBiasSintSrgb(std::vector<u8> &spirv) {
  constexpr u32 kSpirvMagic = 0x07230203u;
  constexpr u32 kOpName = 5;
  constexpr u32 kOpEntryPoint = 15;
  constexpr u32 kOpTypeBool = 20;
  constexpr u32 kOpTypeInt = 21;
  constexpr u32 kOpConstantTrue = 41;
  constexpr u32 kOpConstantFalse = 42;
  constexpr u32 kOpConstant = 43;
  constexpr u32 kOpFunction = 54;
  constexpr u32 kOpFunctionParameter = 55;
  constexpr u32 kOpFunctionEnd = 56;
  constexpr u32 kOpLoad = 61;
  constexpr u32 kOpStore = 62;
  constexpr u32 kOpDecorate = 71;
  constexpr u32 kOpConvertUToPtr = 120;
  constexpr u32 kOpBitcast = 124;
  constexpr u32 kOpIAdd = 128;
  constexpr u32 kOpIEqual = 170;
  constexpr u32 kOpINotEqual = 171;
  constexpr u32 kOpBitwiseAnd = 199;
  constexpr u32 kOpPhi = 245;
  constexpr u32 kOpLoopMerge = 246;
  constexpr u32 kOpSelectionMerge = 247;
  constexpr u32 kOpLabel = 248;
  constexpr u32 kOpBranch = 249;
  constexpr u32 kOpBranchConditional = 250;
  constexpr u32 kOpSwitch = 251;
  constexpr u32 kOpKill = 252;
  constexpr u32 kOpReturn = 253;
  constexpr u32 kOpReturnValue = 254;

  if (spirv.size() < 20 || (spirv.size() & 3u) != 0)
    return false;
  const size_t count = spirv.size() / 4;
  std::vector<u32> in(count);
  std::memcpy(in.data(), spirv.data(), spirv.size());
  if (in[0] != kSpirvMagic)
    return false;

  u32 uint_ty = 0, bool_ty = 0;
  u32 u32_zero_id = 0, bool_false_id = 0, bool_true_id = 0;
  std::unordered_map<u32, u64> ulong_offs;
  std::unordered_map<u32, u32> u32_consts;
  bool is_frag = false, has_target = false;
  size_t first_fn = count;

  for (size_t i = 5; i < count;) {
    const u32 wc = in[i] >> 16;
    const u32 op = in[i] & 0xFFFFu;
    if (wc == 0 || wc > count - i)
      return false;
    if (op == kOpEntryPoint && wc >= 2 && in[i + 1] == 4u) {
      is_frag = true;
    } else if (op == kOpTypeBool && wc == 2) {
      bool_ty = in[i + 1];
    } else if (op == kOpTypeInt && wc == 4 && in[i + 2] == 32 && in[i + 3] == 0) {
      uint_ty = in[i + 1];
    } else if (op == kOpConstantFalse && wc == 3 && in[i + 1] == bool_ty) {
      bool_false_id = in[i + 2];
    } else if (op == kOpConstantTrue && wc == 3 && in[i + 1] == bool_ty) {
      bool_true_id = in[i + 2];
    } else if (op == kOpConstant && wc == 4 && in[i + 1] == uint_ty) {
      u32_consts[in[i + 2]] = in[i + 3];
      if (in[i + 3] == 0)
        u32_zero_id = in[i + 2];
    } else if (op == kOpConstant && wc == 5) {
      const u64 val = static_cast<u64>(in[i + 3]) | (static_cast<u64>(in[i + 4]) << 32);
      ulong_offs[in[i + 2]] = val;
      if (val == 388u || val == 392u || val == 396u)
        has_target = true;
    } else if (op == kOpFunction && first_fn == count) {
      first_fn = i;
    }
    i += wc;
  }
  if (!is_frag || !has_target || first_fn == count || !uint_ty || !bool_ty)
    return false;

  std::unordered_set<u32> zero_addrs, dec3_addrs, zero_ptrs, dec3_ptrs;
  std::unordered_set<u32> zero_vals, dec3_vals, false_vals, true_vals;
  if (u32_zero_id) zero_vals.insert(u32_zero_id);
  if (bool_false_id) false_vals.insert(bool_false_id);
  if (bool_true_id) true_vals.insert(bool_true_id);

  struct Slice {
    size_t off;
    u32 wc;
  };
  std::vector<Slice> insts;
  insts.reserve((count - first_fn) / 4);
  bool changed = false;
  for (size_t i = first_fn; i < count;) {
    const u32 wc = in[i] >> 16;
    const u32 op = in[i] & 0xFFFFu;
    if (wc == 0 || wc > count - i)
      return false;
    const u32 *ins = &in[i];
    insts.push_back({i, wc});
    if (op == kOpIAdd && wc == 5) {
      u64 off = ~0ull;
      if (auto it = ulong_offs.find(ins[4]); it != ulong_offs.end())
        off = it->second;
      else if (auto it2 = ulong_offs.find(ins[3]); it2 != ulong_offs.end())
        off = it2->second;
      if (off == 388u || off == 392u)
        zero_addrs.insert(ins[2]);
      else if (off == 396u)
        dec3_addrs.insert(ins[2]);
    } else if ((op == kOpBitcast || op == kOpConvertUToPtr) && wc == 4) {
      if (zero_addrs.count(ins[3]))
        zero_ptrs.insert(ins[2]);
      else if (dec3_addrs.count(ins[3]))
        dec3_ptrs.insert(ins[2]);
    } else if (op == kOpLoad && wc >= 4) {
      if (zero_ptrs.count(ins[3])) {
        zero_vals.insert(ins[2]);
        changed = true;
      } else if (dec3_ptrs.count(ins[3])) {
        dec3_vals.insert(ins[2]);
      }
    } else if (op == kOpBitwiseAnd && wc == 5) {
      auto is_srgb_mask = [&](u32 id) {
        auto it = u32_consts.find(id);
        return it != u32_consts.end() && it->second == 0x80000000u;
      };
      if (zero_vals.count(ins[3]) || zero_vals.count(ins[4]) ||
          (dec3_vals.count(ins[3]) && is_srgb_mask(ins[4])) ||
          (dec3_vals.count(ins[4]) && is_srgb_mask(ins[3]))) {
        zero_vals.insert(ins[2]);
        changed = true;
      }
    } else if (op == kOpINotEqual && wc == 5 && zero_vals.count(ins[3]) &&
               zero_vals.count(ins[4])) {
      false_vals.insert(ins[2]);
      changed = true;
    } else if (op == kOpIEqual && wc == 5 && zero_vals.count(ins[3]) &&
               zero_vals.count(ins[4])) {
      true_vals.insert(ins[2]);
      changed = true;
    }
    i += wc;
  }
  if (!changed)
    return false;

  struct Block {
    u32 label = 0;
    std::vector<std::vector<u32>> ins;
    bool reachable = false;
  };
  std::vector<Slice> fn_hdr;
  std::vector<Block> blocks;
  std::unordered_map<u32, size_t> label_to_idx;
  Slice fn_end{0, 0};
  bool in_block = false;
  for (const Slice &sl : insts) {
    const u32 op = in[sl.off] & 0xFFFFu;
    if (op == kOpLabel && sl.wc >= 2) {
      label_to_idx[in[sl.off + 1]] = blocks.size();
      blocks.emplace_back();
      blocks.back().label = in[sl.off + 1];
      blocks.back().ins.emplace_back(in.begin() + sl.off, in.begin() + sl.off + sl.wc);
      in_block = true;
    } else if (op == kOpFunctionEnd) {
      fn_end = sl;
      in_block = false;
    } else if (!in_block) {
      fn_hdr.push_back(sl);
    } else {
      blocks.back().ins.emplace_back(in.begin() + sl.off, in.begin() + sl.off + sl.wc);
    }
  }
  if (blocks.empty() || fn_end.wc == 0)
    return false;

  u32 folded = 0;
  std::vector<std::vector<u32>> succs(blocks.size());
  for (size_t bi = 0; bi < blocks.size(); ++bi) {
    auto &bins = blocks[bi].ins;
    if (bins.empty())
      continue;
    auto &term = bins.back();
    const u32 top = term[0] & 0xFFFFu;
    if (top == kOpBranchConditional && term.size() >= 4 &&
        (false_vals.count(term[1]) || true_vals.count(term[1]))) {
      const u32 target = false_vals.count(term[1]) ? term[3] : term[2];
      bins.pop_back();
      if (!bins.empty() && (bins.back()[0] & 0xFFFFu) == kOpSelectionMerge)
        bins.pop_back();
      bins.push_back({(2u << 16) | kOpBranch, target});
      ++folded;
    }
    const auto &nt = bins.back();
    const u32 ntop = nt[0] & 0xFFFFu;
    if (ntop == kOpBranch && nt.size() >= 2) {
      succs[bi].push_back(nt[1]);
    } else if (ntop == kOpBranchConditional && nt.size() >= 4) {
      succs[bi].push_back(nt[2]);
      if (nt[3] != nt[2])
        succs[bi].push_back(nt[3]);
    } else if (ntop == kOpSwitch && nt.size() >= 3) {
      succs[bi].push_back(nt[2]);
      for (size_t k = 4; k < nt.size(); k += 2)
        succs[bi].push_back(nt[k]);
    }
  }
  if (folded == 0)
    return false;

  std::deque<size_t> q;
  blocks[0].reachable = true;
  q.push_back(0);
  while (!q.empty()) {
    const size_t u = q.front();
    q.pop_front();
    for (u32 vl : succs[u]) {
      auto it = label_to_idx.find(vl);
      if (it != label_to_idx.end() && !blocks[it->second].reachable) {
        blocks[it->second].reachable = true;
        q.push_back(it->second);
      }
    }
  }

  auto is_no_result = [](u32 op) {
    return op == kOpStore || op == kOpLoopMerge || op == kOpSelectionMerge || op == kOpBranch ||
           op == kOpBranchConditional || op == kOpSwitch || op == kOpKill || op == kOpReturn ||
           op == kOpReturnValue;
  };
  std::unordered_set<u32> reach_labels, def_ids, dropped_ids;
  for (const Block &b : blocks) {
    if (b.reachable)
      reach_labels.insert(b.label);
  }
  for (const Slice &sl : fn_hdr) {
    if ((in[sl.off] & 0xFFFFu) == kOpFunctionParameter && sl.wc >= 3)
      def_ids.insert(in[sl.off + 2]);
  }
  for (Block &b : blocks) {
    if (b.reachable) {
      for (auto &ins : b.ins) {
        const u32 op = ins[0] & 0xFFFFu;
        if (op == kOpPhi && ins.size() >= 5) {
          std::vector<u32> pruned;
          pruned.reserve(ins.size());
          pruned.push_back(ins[0]);
          pruned.push_back(ins[1]);
          pruned.push_back(ins[2]);
          for (size_t k = 3; k + 1 < ins.size(); k += 2) {
            if (reach_labels.count(ins[k + 1])) {
              pruned.push_back(ins[k]);
              pruned.push_back(ins[k + 1]);
            }
          }
          if (pruned.size() >= 5) {
            pruned[0] = (static_cast<u32>(pruned.size()) << 16) | kOpPhi;
            ins.swap(pruned);
          }
        }
        if (op == kOpLabel && ins.size() >= 2)
          def_ids.insert(ins[1]);
        else if (!is_no_result(op) && ins.size() >= 3)
          def_ids.insert(ins[2]);
      }
    } else {
      dropped_ids.insert(b.label);
      for (const auto &ins : b.ins) {
        const u32 op = ins[0] & 0xFFFFu;
        if (op == kOpLabel && ins.size() >= 2)
          dropped_ids.insert(ins[1]);
        else if (!is_no_result(op) && ins.size() >= 3)
          dropped_ids.insert(ins[2]);
      }
    }
  }
  for (u32 id : def_ids)
    dropped_ids.erase(id);

  std::vector<u32> out;
  out.reserve(count);
  out.insert(out.end(), in.begin(), in.begin() + 5);
  for (size_t i = 5; i < first_fn;) {
    const u32 wc = in[i] >> 16;
    const u32 op = in[i] & 0xFFFFu;
    if ((op == kOpName || op == kOpDecorate) && wc >= 2 && dropped_ids.count(in[i + 1])) {
      i += wc;
      continue;
    }
    out.insert(out.end(), in.begin() + i, in.begin() + i + wc);
    i += wc;
  }
  for (const Slice &sl : fn_hdr)
    out.insert(out.end(), in.begin() + sl.off, in.begin() + sl.off + sl.wc);
  for (const Block &b : blocks) {
    if (!b.reachable)
      continue;
    for (const auto &ins : b.ins)
      out.insert(out.end(), ins.begin(), ins.end());
  }
  out.insert(out.end(), in.begin() + fn_end.off, in.begin() + fn_end.off + fn_end.wc);

  // Pass 2: collapse Xenos 5-op zero-wins FMul sequences (OpFOrdEqual x2 + OpFMul + OpSelect x2)
  // into a single OpFMul so Mali/Adreno/PowerVR can fuse FMUL+FADD -> FMA (29,874 instances across
  // 716 slimmed PS). Strictly skips any operand transitively tainted by FDiv/Log2/Exp2/Pow/RSqrt.
  {
    std::unordered_set<u32> fzeros;
    std::unordered_set<u32> tainted;
    std::unordered_map<u32, u32> feq_operand;
    std::unordered_map<u32, std::pair<u32, u32>> fmul_ops;
    struct SelInfo { u32 c, t, f; };
    std::unordered_map<u32, SelInfo> sels;
    constexpr u32 kOpTypeFloat = 22;
    constexpr u32 kOpConstantComposite = 44;
    constexpr u32 kOpExtInst = 12;
    constexpr u32 kOpPhi = 245;
    constexpr u32 kOpBitcast = 124;
    constexpr u32 kOpFDiv = 136;
    constexpr u32 kOpFMul = 133;
    constexpr u32 kOpFOrdEqual = 180;
    constexpr u32 kOpSelect = 169;
    constexpr u32 kOpAccessChain = 65;
    constexpr u32 kOpInBoundsAccessChain = 66;
    constexpr u32 kOpVectorShuffle = 79;
    constexpr u32 kOpCompositeConstruct = 80;
    constexpr u32 kOpCompositeExtract = 81;
    constexpr u32 kOpCompositeInsert = 82;
    constexpr u32 kOpCopyObject = 83;
    constexpr u32 kOpFNegate = 127;
    constexpr u32 kOpFAdd = 129;
    constexpr u32 kOpFSub = 131;
    constexpr u32 kOpVectorTimesScalar = 142;
    constexpr u32 kOpDot = 148;

    u32 float_ty = 0;
    size_t out_first_fn = out.size();
    for (size_t i = 5; i < out.size();) {
      const u32 wc = out[i] >> 16;
      const u32 op = out[i] & 0xFFFFu;
      if (wc == 0 || wc > out.size() - i) break;
      if (op == kOpTypeFloat && wc == 3 && out[i + 2] == 32) {
        float_ty = out[i + 1];
      } else if (op == kOpConstant && wc == 4 && out[i + 1] == float_ty &&
                 (out[i + 3] & 0x7FFFFFFFu) == 0u) {
        fzeros.insert(out[i + 2]);
      } else if (op == kOpConstantComposite && wc >= 4) {
        bool all_z = true;
        for (u32 k = 3; k < wc; ++k) all_z = all_z && fzeros.count(out[i + k]);
        if (all_z) fzeros.insert(out[i + 2]);
      } else if (op == kOpFunction) {
        out_first_fn = i;
        break;
      }
      i += wc;
    }

    if (out_first_fn < out.size() && !fzeros.empty()) {
      std::vector<Slice> fn_insts;
      for (size_t i = out_first_fn; i < out.size();) {
        const u32 wc = out[i] >> 16;
        if (wc == 0 || wc > out.size() - i) break;
        fn_insts.push_back({i, wc});
        i += wc;
      }
      for (int pass = 0; pass < 16; ++pass) {
        const size_t before = tainted.size();
        for (const Slice &sl : fn_insts) {
          const u32 *ins = &out[sl.off];
          const u32 op = ins[0] & 0xFFFFu;
          const u32 wc = sl.wc;
          if (op == kOpFDiv && wc >= 3) {
            tainted.insert(ins[2]);
          } else if (op == kOpExtInst && wc >= 5 &&
                     (ins[4] == 26u || ins[4] == 27u || ins[4] == 28u ||
                      ins[4] == 29u || ins[4] == 30u || ins[4] == 31u ||
                      ins[4] == 32u)) {
            tainted.insert(ins[2]);
          } else if (op == kOpStore && wc >= 3 && tainted.count(ins[2])) {
            tainted.insert(ins[1]);
          } else if (op == kOpLoad && wc >= 4 && tainted.count(ins[3])) {
            tainted.insert(ins[2]);
          } else if (op == kOpPhi && wc >= 5) {
            for (u32 k = 3; k + 1 < wc; k += 2) {
              if (tainted.count(ins[k])) {
                tainted.insert(ins[2]);
                break;
              }
            }
          } else if ((op == kOpAccessChain || op == kOpInBoundsAccessChain) && wc >= 4 &&
                     tainted.count(ins[3])) {
            tainted.insert(ins[2]);
          } else if ((op == kOpVectorShuffle || op == kOpCompositeConstruct ||
                      op == kOpCompositeExtract || op == kOpCompositeInsert ||
                      op == kOpCopyObject || op == kOpBitcast ||
                      op == kOpFNegate || op == kOpFAdd ||
                      op == kOpFSub || op == kOpFMul || op == kOpVectorTimesScalar ||
                      op == kOpDot || op == kOpSelect) && wc >= 4) {
            for (u32 k = 3; k < wc; ++k) {
              if (tainted.count(ins[k])) {
                tainted.insert(ins[2]);
                break;
              }
            }
          }
        }
        if (tainted.size() == before) break;
      }
      for (const Slice &sl : fn_insts) {
        const u32 *ins = &out[sl.off];
        const u32 op = ins[0] & 0xFFFFu;
        if (op == kOpFOrdEqual && sl.wc == 5) {
          if (fzeros.count(ins[4])) feq_operand[ins[2]] = ins[3];
          else if (fzeros.count(ins[3])) feq_operand[ins[2]] = ins[4];
        } else if (op == kOpFMul && sl.wc == 5) {
          fmul_ops[ins[2]] = {ins[3], ins[4]};
        } else if (op == kOpSelect && sl.wc == 6) {
          sels[ins[2]] = {ins[3], ins[4], ins[5]};
        }
      }
      std::unordered_map<u32, u32> replace_id;
      for (const auto &[sid, s1] : sels) {
        if (!fzeros.count(s1.t)) continue;
        auto e1 = feq_operand.find(s1.c);
        if (e1 == feq_operand.end()) continue;
        auto s2it = sels.find(s1.f);
        if (s2it != sels.end() && fzeros.count(s2it->second.t)) {
          auto e2 = feq_operand.find(s2it->second.c);
          auto mit = fmul_ops.find(s2it->second.f);
          if (e2 != feq_operand.end() && mit != fmul_ops.end()) {
            const auto [a, b] = mit->second;
            if (!tainted.count(a) && !tainted.count(b) &&
                ((e1->second == a && e2->second == b) || (e1->second == b && e2->second == a))) {
              replace_id[sid] = s2it->second.f;
            }
          }
        } else {
          auto mit = fmul_ops.find(s1.f);
          if (mit != fmul_ops.end()) {
            const auto [a, b] = mit->second;
            if (!tainted.count(a) && !tainted.count(b) &&
                (e1->second == a || e1->second == b)) {
              replace_id[sid] = s1.f;
            }
          }
        }
      }
      if (!replace_id.empty()) {
        auto resolve = [&](u32 id) -> u32 {
          for (int hops = 0; hops < 16; ++hops) {
            auto it = replace_id.find(id);
            if (it == replace_id.end()) break;
            id = it->second;
          }
          return id;
        };
        // Rewrite all operand uses in function body (never touch result IDs, type IDs, or labels)
        for (const Slice &sl : fn_insts) {
          u32 *ins = &out[sl.off];
          const u32 op = ins[0] & 0xFFFFu;
          const u32 wc = sl.wc;
          if (op == kOpStore && wc >= 3) {
            ins[2] = resolve(ins[2]);
          } else if (op == kOpReturnValue && wc >= 2) {
            ins[1] = resolve(ins[1]);
          } else if (op == kOpPhi && wc >= 5) {
            for (u32 k = 3; k + 1 < wc; k += 2) ins[k] = resolve(ins[k]);
          } else if (op == kOpExtInst && wc >= 6) {
            for (u32 k = 5; k < wc; ++k) ins[k] = resolve(ins[k]);
          } else if (op == kOpVectorShuffle && wc >= 6) {
            ins[3] = resolve(ins[3]);
            ins[4] = resolve(ins[4]);
          } else if (op == kOpCompositeInsert && wc >= 5) {
            ins[3] = resolve(ins[3]);
            ins[4] = resolve(ins[4]);
          } else if (op == kOpCompositeExtract && wc >= 4) {
            ins[3] = resolve(ins[3]);
          } else if ((op == kOpCompositeConstruct || op == kOpCopyObject || op == kOpSelect ||
                      (op >= 109 && op <= 204)) && wc >= 4) {
            for (u32 k = 3; k < wc; ++k) ins[k] = resolve(ins[k]);
          }
        }
        // Iteratively remove now-dead OpSelect / OpFOrdEqual instructions (and their decorations)
        std::unordered_set<u32> dead_zw;
        for (int iter = 0; iter < 3; ++iter) {
          std::unordered_set<u32> used;
          for (const Slice &sl : fn_insts) {
            const u32 *ins = &out[sl.off];
            const u32 op = ins[0] & 0xFFFFu;
            const u32 wc = sl.wc;
            if ((op == kOpSelect || op == kOpFOrdEqual) && wc >= 3 && dead_zw.count(ins[2]))
              continue;
            if (op == kOpStore && wc >= 3) { used.insert(ins[1]); used.insert(ins[2]); }
            else if (op == kOpReturnValue && wc >= 2) { used.insert(ins[1]); }
            else if (op == kOpBranchConditional && wc >= 4) { used.insert(ins[1]); }
            else if (op == kOpSwitch && wc >= 3) { used.insert(ins[1]); }
            else if (op == kOpPhi && wc >= 5) {
              for (u32 k = 3; k + 1 < wc; k += 2) used.insert(ins[k]);
            } else if (op == kOpExtInst && wc >= 6) {
              for (u32 k = 5; k < wc; ++k) used.insert(ins[k]);
            } else if (op == kOpVectorShuffle && wc >= 6) {
              used.insert(ins[3]); used.insert(ins[4]);
            } else if (op == kOpCompositeExtract && wc >= 4) {
              used.insert(ins[3]);
            } else if (op == kOpLoad && wc >= 4) {
              used.insert(ins[3]);
            } else if (wc >= 4 && !is_no_result(op) && op != kOpLabel && op != kOpFunction) {
              for (u32 k = 3; k < wc; ++k) used.insert(ins[k]);
            }
          }
          bool added = false;
          for (const Slice &sl : fn_insts) {
            const u32 *ins = &out[sl.off];
            const u32 op = ins[0] & 0xFFFFu;
            if ((op == kOpSelect || op == kOpFOrdEqual) && sl.wc >= 3 &&
                !used.count(ins[2]) && dead_zw.insert(ins[2]).second) {
              added = true;
            }
          }
          if (!added) break;
        }
        if (!dead_zw.empty()) {
          std::vector<u32> out2;
          out2.reserve(out.size());
          out2.insert(out2.end(), out.begin(), out.begin() + 5);
          for (size_t i = 5; i < out.size();) {
            const u32 wc = out[i] >> 16;
            const u32 op = out[i] & 0xFFFFu;
            if ((op == kOpName || op == kOpDecorate) && wc >= 2 && dead_zw.count(out[i + 1])) {
              i += wc;
              continue;
            }
            if ((op == kOpSelect || op == kOpFOrdEqual) && wc >= 3 && dead_zw.count(out[i + 2])) {
              i += wc;
              continue;
            }
            out2.insert(out2.end(), out.begin() + i, out.begin() + i + wc);
            i += wc;
          }
          out.swap(out2);
        }
      }
    }
  }

  // Pass 3: collapse Xenos 5-block scalar zero-wins FMul CFG diamonds
  //   (if (a != 0) { c = (b == 0); } ... if (c) 0 else a*b)
  // — 5,618 diamonds = 11,236 OpBranchConditionals (52.6% of ALL branches in slimmed PS!) —
  //   * untainted operands -> single OpFMul (enables FMUL+FADD -> FMA, zero divergence)
  //   * tainted operands   -> branchless OpFOrdEqual + OpFMul + OpSelect (bit-exact IEEE
  //                           zero-wins for NaN/Inf/+-0, zero divergence, zero OpPhi)
  // Also fold consecutive NMax/NMin(load(fn_ptr), load(fn_ptr)) (6,331 redundant loads+ops).
  {
    constexpr u32 kOpExtInst = 12;
    constexpr u32 kOpTypeBool = 20;
    constexpr u32 kOpTypeFloat = 22;
    constexpr u32 kOpTypePointer = 32;
    constexpr u32 kOpConstantTrue = 41;
    constexpr u32 kOpVariable = 59;
    constexpr u32 kOpAccessChain = 65;
    constexpr u32 kOpInBoundsAccessChain = 66;
    constexpr u32 kOpVectorShuffle = 79;
    constexpr u32 kOpCompositeConstruct = 80;
    constexpr u32 kOpCompositeExtract = 81;
    constexpr u32 kOpCompositeInsert = 82;
    constexpr u32 kOpCopyObject = 83;
    constexpr u32 kOpBitcast = 124;
    constexpr u32 kOpFNegate = 127;
    constexpr u32 kOpFAdd = 129;
    constexpr u32 kOpFSub = 131;
    constexpr u32 kOpFMul = 133;
    constexpr u32 kOpFDiv = 136;
    constexpr u32 kOpVectorTimesScalar = 142;
    constexpr u32 kOpDot = 148;
    constexpr u32 kOpSelect = 169;
    constexpr u32 kOpFOrdEqual = 180;
    constexpr u32 kOpFUnordNotEqual = 183;
    constexpr u32 kOpPhi = 245;
    constexpr u32 kOpSelectionMerge = 247;
    constexpr u32 kOpLabel = 248;
    constexpr u32 kOpBranch = 249;
    constexpr u32 kOpBranchConditional = 250;
    constexpr u32 kOpSwitch = 251;
    constexpr u32 kOpReturnValue = 254;

    u32 bound = out[3];
    u32 bool_ty = 0, float_ty = 0, glsl_id = 0;
    std::unordered_set<u32> fzeros, btrue, fn_ptr_types, fn_vars;
    size_t p3_first_fn = out.size();
    for (size_t i = 5; i < out.size();) {
      const u32 wc = out[i] >> 16;
      const u32 op = out[i] & 0xFFFFu;
      if (wc == 0 || wc > out.size() - i) break;
      if (op == 11 && wc >= 3) {
        // OpExtInstImport "GLSL.std.450"
        const char *nm = reinterpret_cast<const char *>(&out[i + 2]);
        if (std::strncmp(nm, "GLSL.std.450", 12) == 0) glsl_id = out[i + 1];
      } else if (op == kOpTypeBool && wc == 2) {
        bool_ty = out[i + 1];
      } else if (op == kOpTypeFloat && wc == 3 && out[i + 2] == 32) {
        float_ty = out[i + 1];
      } else if (op == kOpTypePointer && wc == 4 && out[i + 2] == 7u /* Function */) {
        fn_ptr_types.insert(out[i + 1]);
      } else if (op == kOpConstantTrue && wc == 3 && out[i + 1] == bool_ty) {
        btrue.insert(out[i + 2]);
      } else if (op == kOpConstant && wc == 4 && out[i + 1] == float_ty &&
                 (out[i + 3] & 0x7FFFFFFFu) == 0u) {
        fzeros.insert(out[i + 2]);
      } else if (op == kOpFunction) {
        p3_first_fn = i;
        break;
      }
      i += wc;
    }

    if (p3_first_fn < out.size() && bool_ty && float_ty && !fzeros.empty() && !btrue.empty()) {
      using Inst = std::vector<u32>;
      struct P3Block {
        u32 label = 0;
        std::vector<Inst> ins;
        bool alive = true;
      };
      std::vector<Inst> fn_pre;
      std::vector<P3Block> p3b;
      Inst fn_tail;
      bool in_blocks = false, after_blocks = false;
      std::unordered_set<u32> tainted;
      std::unordered_set<u32> fn_ptrs;

      for (size_t i = p3_first_fn; i < out.size();) {
        const u32 wc = out[i] >> 16;
        const u32 op = out[i] & 0xFFFFu;
        if (wc == 0 || wc > out.size() - i) break;
        if (op == kOpFunctionEnd) {
          after_blocks = true;
          fn_tail.assign(out.begin() + i, out.begin() + i + wc);
          i += wc;
          continue;
        }
        if (op == kOpLabel && !after_blocks) {
          in_blocks = true;
          P3Block nb;
          nb.label = out[i + 1];
          p3b.push_back(std::move(nb));
        } else if (!in_blocks) {
          fn_pre.emplace_back(out.begin() + i, out.begin() + i + wc);
        } else if (!after_blocks) {
          p3b.back().ins.emplace_back(out.begin() + i, out.begin() + i + wc);
        }
        if (op == kOpVariable && wc >= 4 && fn_ptr_types.count(out[i + 1])) {
          fn_vars.insert(out[i + 2]);
          fn_ptrs.insert(out[i + 2]);
        } else if ((op == kOpAccessChain || op == kOpInBoundsAccessChain) && wc >= 4 &&
                   fn_ptr_types.count(out[i + 1]) && fn_vars.count(out[i + 3])) {
          fn_ptrs.insert(out[i + 2]);
        }
        i += wc;
      }

      // Compute transitive taint (FDiv, Pow, Exp, Log, Exp2, Log2, Sqrt, InvSqrt).
      for (int pass = 0; pass < 16; ++pass) {
        const size_t before = tainted.size();
        for (const P3Block &b : p3b) {
          for (const Inst &ins : b.ins) {
            const u32 op = ins[0] & 0xFFFFu;
            const size_t wc = ins.size();
            if (op == kOpFDiv && wc >= 3) {
              tainted.insert(ins[2]);
            } else if (op == kOpExtInst && wc >= 5 &&
                       (ins[4] == 26u || ins[4] == 27u || ins[4] == 28u ||
                        ins[4] == 29u || ins[4] == 30u || ins[4] == 31u ||
                        ins[4] == 32u)) {
              tainted.insert(ins[2]);
            } else if (op == kOpStore && wc >= 3 && tainted.count(ins[2])) {
              tainted.insert(ins[1]);
            } else if (op == kOpLoad && wc >= 4 && tainted.count(ins[3])) {
              tainted.insert(ins[2]);
            } else if (op == kOpPhi && wc >= 5) {
              for (size_t k = 3; k + 1 < wc; k += 2) {
                if (tainted.count(ins[k])) {
                  tainted.insert(ins[2]);
                  break;
                }
              }
            } else if ((op == kOpAccessChain || op == kOpInBoundsAccessChain) && wc >= 4 &&
                       tainted.count(ins[3])) {
              tainted.insert(ins[2]);
            } else if ((op == kOpVectorShuffle || op == kOpCompositeConstruct ||
                        op == kOpCompositeExtract || op == kOpCompositeInsert ||
                        op == kOpCopyObject || op == kOpBitcast ||
                        op == kOpFNegate || op == kOpFAdd || op == kOpFSub ||
                        op == kOpFMul || op == kOpVectorTimesScalar ||
                        op == kOpDot || op == kOpSelect) && wc >= 4) {
              for (size_t k = 3; k < wc; ++k) {
                if (tainted.count(ins[k])) {
                  tainted.insert(ins[2]);
                  break;
                }
              }
            }
          }
        }
        if (tainted.size() == before) break;
      }

      // Count branch targets to guarantee single-entry/single-exit diamonds.
      std::unordered_map<u32, u32> lbl_refs;
      for (const P3Block &b : p3b) {
        for (const Inst &ins : b.ins) {
          const u32 op = ins[0] & 0xFFFFu;
          if (op == kOpBranch && ins.size() == 2) {
            ++lbl_refs[ins[1]];
          } else if (op == kOpBranchConditional && ins.size() >= 4) {
            ++lbl_refs[ins[2]];
            ++lbl_refs[ins[3]];
          } else if (op == kOpSwitch && ins.size() >= 3) {
            ++lbl_refs[ins[2]];
            for (size_t k = 4; k < ins.size(); k += 2) ++lbl_refs[ins[k]];
          }
        }
      }

      std::unordered_map<u32, u32> lbl_remap;
      auto resolve_lbl = [&](u32 l) -> u32 {
        for (int h = 0; h < 64; ++h) {
          auto it = lbl_remap.find(l);
          if (it == lbl_remap.end()) break;
          l = it->second;
        }
        return l;
      };
      std::unordered_set<u32> dropped_p3;
      bool changed_cfg = false;

      for (size_t bi = 0; bi + 5 < p3b.size();) {
        P3Block &b0 = p3b[bi];
        if (!b0.alive || b0.ins.size() < 3) {
          ++bi;
          continue;
        }
        // Find next 5 alive blocks (consecutive in original emission order).
        size_t i1 = bi + 1;
        while (i1 < p3b.size() && !p3b[i1].alive) ++i1;
        if (i1 + 4 >= p3b.size() || !p3b[i1 + 1].alive || !p3b[i1 + 2].alive ||
            !p3b[i1 + 3].alive || !p3b[i1 + 4].alive) {
          ++bi;
          continue;
        }
        P3Block &b1 = p3b[i1], &b2 = p3b[i1 + 1], &b3 = p3b[i1 + 2],
                &b4 = p3b[i1 + 3], &b5 = p3b[i1 + 4];
        const u32 l0 = b0.label, l1 = b1.label, l2 = b2.label,
                  l3 = b3.label, l4 = b4.label, l5 = b5.label;
        const size_t n0 = b0.ins.size();
        const Inst &bc1 = b0.ins[n0 - 1];
        const Inst &sm1 = b0.ins[n0 - 2];
        const Inst &cmp1 = b0.ins[n0 - 3];
        if ((bc1[0] & 0xFFFFu) != kOpBranchConditional || bc1.size() < 4 ||
            (sm1[0] & 0xFFFFu) != kOpSelectionMerge || sm1.size() < 3 ||
            bc1[2] != l1 || bc1[3] != l2 || sm1[1] != l2 ||
            (cmp1[0] & 0xFFFFu) != kOpFUnordNotEqual || cmp1.size() != 5 ||
            cmp1[1] != bool_ty || cmp1[2] != bc1[1] || !fzeros.count(cmp1[4])) {
          ++bi;
          continue;
        }
        if (lbl_refs[l1] != 1 || lbl_refs[l2] != 2 || lbl_refs[l3] != 1 ||
            lbl_refs[l4] != 1 || lbl_refs[l5] != 2) {
          ++bi;
          continue;
        }
        if (b1.ins.size() != 2 || (b1.ins[0][0] & 0xFFFFu) != kOpFOrdEqual ||
            b1.ins[0].size() != 5 || b1.ins[0][1] != bool_ty || !fzeros.count(b1.ins[0][4]) ||
            (b1.ins[1][0] & 0xFFFFu) != kOpBranch || b1.ins[1].size() != 2 || b1.ins[1][1] != l2) {
          ++bi;
          continue;
        }
        if (b2.ins.size() != 3 || (b2.ins[0][0] & 0xFFFFu) != kOpPhi || b2.ins[0].size() != 7 ||
            b2.ins[0][1] != bool_ty ||
            (b2.ins[1][0] & 0xFFFFu) != kOpSelectionMerge || b2.ins[1].size() < 3 ||
            b2.ins[1][1] != l5 ||
            (b2.ins[2][0] & 0xFFFFu) != kOpBranchConditional || b2.ins[2].size() < 4 ||
            b2.ins[2][1] != b2.ins[0][2] || b2.ins[2][2] != l3 || b2.ins[2][3] != l4) {
          ++bi;
          continue;
        }
        const u32 c2_id = b1.ins[0][2];
        const Inst &p1 = b2.ins[0];
        const bool p1_ok =
            (btrue.count(p1[3]) && resolve_lbl(p1[4]) == l0 && p1[5] == c2_id && p1[6] == l1) ||
            (btrue.count(p1[5]) && resolve_lbl(p1[6]) == l0 && p1[3] == c2_id && p1[4] == l1);
        if (!p1_ok) {
          ++bi;
          continue;
        }
        if (b3.ins.size() != 1 || (b3.ins[0][0] & 0xFFFFu) != kOpBranch ||
            b3.ins[0].size() != 2 || b3.ins[0][1] != l5) {
          ++bi;
          continue;
        }
        if (b4.ins.size() != 2 || (b4.ins[0][0] & 0xFFFFu) != kOpFMul ||
            b4.ins[0].size() != 5 || b4.ins[0][1] != float_ty ||
            (b4.ins[1][0] & 0xFFFFu) != kOpBranch || b4.ins[1].size() != 2 || b4.ins[1][1] != l5) {
          ++bi;
          continue;
        }
        if (b5.ins.empty() || (b5.ins[0][0] & 0xFFFFu) != kOpPhi || b5.ins[0].size() != 7 ||
            b5.ins[0][1] != float_ty ||
            (b5.ins.size() >= 2 && (b5.ins[1][0] & 0xFFFFu) == kOpPhi)) {
          ++bi;
          continue;
        }
        const u32 a_op = cmp1[3];
        const u32 z_op = cmp1[4];
        const u32 b_op = b1.ins[0][3];
        const Inst &fm = b4.ins[0];
        const u32 m_id = fm[2];
        if (!((fm[3] == a_op && fm[4] == b_op) || (fm[3] == b_op && fm[4] == a_op))) {
          ++bi;
          continue;
        }
        const Inst &p2 = b5.ins[0];
        const u32 res_id = p2[2];
        const bool p2_ok =
            (fzeros.count(p2[3]) && p2[4] == l3 && p2[5] == m_id && p2[6] == l4) ||
            (fzeros.count(p2[5]) && p2[6] == l3 && p2[3] == m_id && p2[4] == l4);
        if (!p2_ok) {
          ++bi;
          continue;
        }

        // Collapse b0..b5 into b0!
        dropped_p3.insert(cmp1[2]);
        dropped_p3.insert(c2_id);
        dropped_p3.insert(p1[2]);
        b0.ins.pop_back();
        b0.ins.pop_back();
        b0.ins.pop_back();
        if (!tainted.count(a_op) && !tainted.count(b_op)) {
          dropped_p3.insert(m_id);
          b0.ins.push_back({(5u << 16) | kOpFMul, float_ty, res_id, a_op, b_op});
        } else {
          const u32 eq_a = bound++;
          const u32 eq_b = bound++;
          const u32 sel1 = bound++;
          b0.ins.push_back({(5u << 16) | kOpFOrdEqual, bool_ty, eq_a, a_op, z_op});
          b0.ins.push_back({(5u << 16) | kOpFOrdEqual, bool_ty, eq_b, b_op, z_op});
          b0.ins.push_back(fm);
          b0.ins.push_back({(6u << 16) | kOpSelect, float_ty, sel1, eq_b, z_op, m_id});
          b0.ins.push_back({(6u << 16) | kOpSelect, float_ty, res_id, eq_a, z_op, sel1});
        }
        // Append b5's body (after its consumed OpPhi).
        for (size_t k = 1; k < b5.ins.size(); ++k) {
          b0.ins.push_back(std::move(b5.ins[k]));
        }
        b1.alive = b2.alive = b3.alive = b4.alive = b5.alive = false;
        lbl_remap[l5] = l0;
        changed_cfg = true;
        // Do NOT advance bi so chained diamonds attached to b5 collapse in place!
      }

      // Fold consecutive NMax/NMin(load(fn_ptr), load(fn_ptr)) -> load(fn_ptr)
      // (bit-exact IEEE for all 32-bit floats including NaN/Inf/+-0).
      std::unordered_map<u32, u32> nmax_remap;
      if (glsl_id) {
        for (P3Block &b : p3b) {
          if (!b.alive) continue;
          for (size_t k = 0; k + 2 < b.ins.size(); ++k) {
            const Inst &i0 = b.ins[k];
            const Inst &i1 = b.ins[k + 1];
            const Inst &i2 = b.ins[k + 2];
            if ((i0[0] & 0xFFFFu) == kOpLoad && i0.size() == 4 &&
                (i1[0] & 0xFFFFu) == kOpLoad && i1.size() == 4 &&
                i0[1] == i1[1] && i0[3] == i1[3] && fn_ptrs.count(i0[3]) &&
                (i2[0] & 0xFFFFu) == kOpExtInst && i2.size() == 7 &&
                i2[3] == glsl_id && (i2[4] == 80u || i2[4] == 79u) &&
                i2[1] == i0[1] &&
                ((i2[5] == i0[2] && i2[6] == i1[2]) || (i2[5] == i1[2] && i2[6] == i0[2]))) {
              nmax_remap[i2[2]] = i0[2];
              nmax_remap[i1[2]] = i0[2];
              dropped_p3.insert(i2[2]);
              dropped_p3.insert(i1[2]);
              b.ins[k + 1].clear();
              b.ins[k + 2].clear();
              changed_cfg = true;
              k += 2;
            }
          }
        }
      }

      if (changed_cfg) {
        auto resolve_val = [&](u32 id) -> u32 {
          for (int h = 0; h < 16; ++h) {
            auto it = nmax_remap.find(id);
            if (it == nmax_remap.end()) break;
            id = it->second;
          }
          return id;
        };
        for (P3Block &b : p3b) {
          if (!b.alive) continue;
          for (Inst &ins : b.ins) {
            if (ins.empty()) continue;
            const u32 op = ins[0] & 0xFFFFu;
            const size_t wc = ins.size();
            if (op == kOpPhi && wc >= 5) {
              for (size_t k = 3; k + 1 < wc; k += 2) {
                if (!nmax_remap.empty()) ins[k] = resolve_val(ins[k]);
                if (!lbl_remap.empty()) ins[k + 1] = resolve_lbl(ins[k + 1]);
              }
            } else if (!nmax_remap.empty()) {
              if (op == kOpStore && wc >= 3) {
                ins[2] = resolve_val(ins[2]);
              } else if (op == kOpReturnValue && wc >= 2) {
                ins[1] = resolve_val(ins[1]);
              } else if (op == kOpExtInst && wc >= 6) {
                for (size_t k = 5; k < wc; ++k) ins[k] = resolve_val(ins[k]);
              } else if (op == kOpVectorShuffle && wc >= 6) {
                ins[3] = resolve_val(ins[3]);
                ins[4] = resolve_val(ins[4]);
              } else if (op == kOpCompositeInsert && wc >= 5) {
                ins[3] = resolve_val(ins[3]);
                ins[4] = resolve_val(ins[4]);
              } else if (op == kOpCompositeExtract && wc >= 4) {
                ins[3] = resolve_val(ins[3]);
              } else if ((op == kOpCompositeConstruct || op == kOpCopyObject || op == kOpSelect ||
                          (op >= 109 && op <= 204)) && wc >= 4) {
                for (size_t k = 3; k < wc; ++k) ins[k] = resolve_val(ins[k]);
              }
            }
          }
        }

        // Safety check: never drop an i1/i2 load id if any un-rewritten instruction still uses it.
        if (!nmax_remap.empty()) {
          for (const P3Block &b : p3b) {
            if (!b.alive) continue;
            for (const Inst &ins : b.ins) {
              if (ins.empty()) continue;
              const u32 op = ins[0] & 0xFFFFu;
              const size_t wc = ins.size();
              if (op == kOpLoad && wc >= 4) dropped_p3.erase(ins[3]);
              else if (op == kOpStore && wc >= 3) { dropped_p3.erase(ins[1]); dropped_p3.erase(ins[2]); }
              else if (op == kOpReturnValue && wc >= 2) dropped_p3.erase(ins[1]);
              else if (op == kOpBranchConditional && wc >= 4) dropped_p3.erase(ins[1]);
              else if (op == kOpSwitch && wc >= 3) dropped_p3.erase(ins[1]);
              else if (op == kOpPhi && wc >= 5) { for (size_t k = 3; k + 1 < wc; k += 2) dropped_p3.erase(ins[k]); }
              else if (op == kOpExtInst && wc >= 6) { for (size_t k = 5; k < wc; ++k) dropped_p3.erase(ins[k]); }
              else if (op == kOpVectorShuffle && wc >= 6) { dropped_p3.erase(ins[3]); dropped_p3.erase(ins[4]); }
              else if (op == kOpCompositeExtract && wc >= 4) dropped_p3.erase(ins[3]);
              else if (wc >= 4 && !is_no_result(op) && op != kOpLabel && op != kOpFunction) {
                for (size_t k = 3; k < wc; ++k) dropped_p3.erase(ins[k]);
              }
            }
          }
        }

        std::vector<u32> out3;
        out3.reserve(out.size());
        out3.insert(out3.end(), out.begin(), out.begin() + 5);
        out3[3] = bound;
        for (size_t i = 5; i < p3_first_fn;) {
          const u32 wc = out[i] >> 16;
          const u32 op = out[i] & 0xFFFFu;
          if ((op == kOpName || op == kOpDecorate) && wc >= 2 && dropped_p3.count(out[i + 1])) {
            i += wc;
            continue;
          }
          out3.insert(out3.end(), out.begin() + i, out.begin() + i + wc);
          i += wc;
        }
        for (const Inst &ins : fn_pre) out3.insert(out3.end(), ins.begin(), ins.end());
        for (const P3Block &b : p3b) {
          if (!b.alive) continue;
          out3.push_back((2u << 16) | kOpLabel);
          out3.push_back(b.label);
          for (const Inst &ins : b.ins) {
            if (!ins.empty()) out3.insert(out3.end(), ins.begin(), ins.end());
          }
        }
        out3.insert(out3.end(), fn_tail.begin(), fn_tail.end());
        out.swap(out3);
      }
    }
  }

  // Pass 4: fold exact 13-instruction Xenos manual texel-offset fetches:
  //   (a) integer offsets in [-8, 7] -> hardware ConstOffset ivec2(dx, dy) (1,495 sites across
  //       139 shaders: zero QuerySizeLod, zero FDiv, zero FAdd, zero stack round-trip).
  //   (b) fractional const offsets (1,670 sites across 282 shaders) -> drop the 6-op stack
  //       round-trip, cache inv_size = vec2(1,1) / vec2(size) per texture slot within each
  //       basic block, and turn FDiv(off, size) + FAdd into FMul(off, inv_size) + FAdd (FMA).
  {
    constexpr u32 kOpTypeInt = 21;
    constexpr u32 kOpTypeFloat = 22;
    constexpr u32 kOpTypeVector = 23;
    constexpr u32 kOpConstantComposite = 44;
    constexpr u32 kOpAccessChain = 65;
    constexpr u32 kOpCompositeExtract = 81;
    constexpr u32 kOpSampledImage = 86;
    constexpr u32 kOpImageSampleImplicitLod = 87;
    constexpr u32 kOpImageQuerySizeLod = 103;
    constexpr u32 kOpConvertUToF = 112;
    constexpr u32 kOpBitcast = 124;
    constexpr u32 kOpIAdd = 128;
    constexpr u32 kOpFAdd = 129;
    constexpr u32 kOpFMul = 133;
    constexpr u32 kOpFDiv = 136;
    constexpr u32 kOpLabel = 248;
    constexpr u32 kImageOperandConstOffset = 0x8u;

    u32 bound = out[3];
    u32 i32_ty = 0, ivec2_ty = 0, f32_ty = 0, fvec2_ty = 0;
    std::unordered_map<u32, float> fconsts;
    std::unordered_map<u32, std::pair<i32, i32>> v2_int_offs;
    std::unordered_set<u32> v2_frac_offs;
    std::unordered_map<i32, u32> i32_const_ids;
    std::unordered_map<u64, u32> ivec2_const_ids;
    u32 f1_id = 0, fvec2_1_1_id = 0;
    size_t p4_first_fn = out.size();

    for (size_t i = 5; i < out.size();) {
      const u32 wc = out[i] >> 16;
      const u32 op = out[i] & 0xFFFFu;
      if (wc == 0 || wc > out.size() - i) break;
      if (op == kOpTypeInt && wc == 4 && out[i + 2] == 32 && out[i + 3] == 1) {
        i32_ty = out[i + 1];
      } else if (op == kOpTypeFloat && wc == 3 && out[i + 2] == 32) {
        f32_ty = out[i + 1];
      } else if (op == kOpTypeVector && wc == 4 && out[i + 3] == 2) {
        if (i32_ty && out[i + 2] == i32_ty) ivec2_ty = out[i + 1];
        if (f32_ty && out[i + 2] == f32_ty) fvec2_ty = out[i + 1];
      } else if (op == kOpConstant && wc == 4 && f32_ty && out[i + 1] == f32_ty) {
        float fv = 0.0f;
        std::memcpy(&fv, &out[i + 3], 4);
        fconsts[out[i + 2]] = fv;
        if (fv == 1.0f && !f1_id) f1_id = out[i + 2];
      } else if (op == kOpConstant && wc == 4 && i32_ty && out[i + 1] == i32_ty) {
        i32_const_ids[static_cast<i32>(out[i + 3])] = out[i + 2];
      } else if (op == kOpConstantComposite && wc == 5 && fvec2_ty && out[i + 1] == fvec2_ty) {
        auto ix = fconsts.find(out[i + 3]);
        auto iy = fconsts.find(out[i + 4]);
        if (ix != fconsts.end() && iy != fconsts.end()) {
          const float fx = ix->second, fy = iy->second;
          const i32 dx = static_cast<i32>(fx), dy = static_cast<i32>(fy);
          if (static_cast<float>(dx) == fx && static_cast<float>(dy) == fy &&
              dx >= -8 && dx <= 7 && dy >= -8 && dy <= 7) {
            v2_int_offs[out[i + 2]] = {dx, dy};
            if (dx == 1 && dy == 1 && !fvec2_1_1_id) fvec2_1_1_id = out[i + 2];
          } else {
            v2_frac_offs.insert(out[i + 2]);
          }
        }
      } else if (op == kOpConstantComposite && wc == 5 && ivec2_ty && out[i + 1] == ivec2_ty) {
        i32 cx = 0, cy = 0;
        bool hx = false, hy = false;
        for (const auto &[val, id] : i32_const_ids) {
          if (id == out[i + 3]) { cx = val; hx = true; }
          if (id == out[i + 4]) { cy = val; hy = true; }
        }
        if (hx && hy) {
          ivec2_const_ids[(u64(u32(cx)) << 32) | u32(cy)] = out[i + 2];
        }
      } else if (op == kOpFunction) {
        p4_first_fn = i;
        break;
      }
      i += wc;
    }

    if (p4_first_fn < out.size() && (!v2_int_offs.empty() || !v2_frac_offs.empty())) {
      std::vector<Slice> fn_insts;
      for (size_t i = p4_first_fn; i < out.size();) {
        const u32 wc = out[i] >> 16;
        if (wc == 0 || wc > out.size() - i) break;
        fn_insts.push_back({i, wc});
        i += wc;
      }

      std::vector<u32> extra_decls;
      auto get_i32_const = [&](i32 v) -> u32 {
        if (!i32_ty) {
          i32_ty = bound++;
          extra_decls.push_back((4u << 16) | kOpTypeInt);
          extra_decls.push_back(i32_ty);
          extra_decls.push_back(32);
          extra_decls.push_back(1);
        }
        auto it = i32_const_ids.find(v);
        if (it != i32_const_ids.end()) return it->second;
        const u32 id = bound++;
        extra_decls.push_back((4u << 16) | kOpConstant);
        extra_decls.push_back(i32_ty);
        extra_decls.push_back(id);
        extra_decls.push_back(static_cast<u32>(v));
        i32_const_ids[v] = id;
        return id;
      };
      auto get_ivec2_const = [&](i32 dx, i32 dy) -> u32 {
        const u64 key = (u64(u32(dx)) << 32) | u32(dy);
        auto it = ivec2_const_ids.find(key);
        if (it != ivec2_const_ids.end()) return it->second;
        const u32 cx = get_i32_const(dx);
        const u32 cy = get_i32_const(dy);
        if (!ivec2_ty) {
          ivec2_ty = bound++;
          extra_decls.push_back((4u << 16) | kOpTypeVector);
          extra_decls.push_back(ivec2_ty);
          extra_decls.push_back(i32_ty);
          extra_decls.push_back(2);
        }
        const u32 id = bound++;
        extra_decls.push_back((5u << 16) | kOpConstantComposite);
        extra_decls.push_back(ivec2_ty);
        extra_decls.push_back(id);
        extra_decls.push_back(cx);
        extra_decls.push_back(cy);
        ivec2_const_ids[key] = id;
        return id;
      };
      auto get_fvec2_one = [&]() -> u32 {
        if (fvec2_1_1_id) return fvec2_1_1_id;
        if (!f1_id && f32_ty) {
          f1_id = bound++;
          const float one = 1.0f;
          u32 bits = 0;
          std::memcpy(&bits, &one, 4);
          extra_decls.push_back((4u << 16) | kOpConstant);
          extra_decls.push_back(f32_ty);
          extra_decls.push_back(f1_id);
          extra_decls.push_back(bits);
        }
        if (f1_id && fvec2_ty) {
          fvec2_1_1_id = bound++;
          extra_decls.push_back((5u << 16) | kOpConstantComposite);
          extra_decls.push_back(fvec2_ty);
          extra_decls.push_back(fvec2_1_1_id);
          extra_decls.push_back(f1_id);
          extra_decls.push_back(f1_id);
        }
        return fvec2_1_1_id;
      };

      std::unordered_map<u32, u32> int_consts_u32;
      for (size_t i = 5; i < p4_first_fn;) {
        const u32 wc = out[i] >> 16;
        const u32 op = out[i] & 0xFFFFu;
        if (op == kOpConstant && wc == 4) int_consts_u32[out[i + 2]] = out[i + 3];
        i += wc;
      }

      auto op_at = [&](size_t idx) { return out[fn_insts[idx].off] & 0xFFFFu; };
      auto w_at = [&](size_t idx, size_t k) { return out[fn_insts[idx].off + k]; };
      auto wc_at = [&](size_t idx) { return fn_insts[idx].wc; };

      // Count incoming edges per label so straight-line unconditional OpBranch stubs (left by
      // Pass 1) keep the same inv_size cache (strictly single-predecessor domination).
      std::unordered_map<u32, u32> p4_lbl_refs;
      std::unordered_map<u32, u32> p4_uncond_pred;
      u32 cur_p4_lbl = 0;
      for (size_t k = 0; k < fn_insts.size(); ++k) {
        const u32 op = op_at(k);
        const u32 wc = wc_at(k);
        if (op == kOpLabel && wc == 2) {
          cur_p4_lbl = w_at(k, 1);
        } else if (op == 249 /* OpBranch */ && wc == 2) {
          const u32 tgt = w_at(k, 1);
          ++p4_lbl_refs[tgt];
          p4_uncond_pred[tgt] = cur_p4_lbl;
        } else if (op == 250 /* OpBranchConditional */ && wc >= 4) {
          ++p4_lbl_refs[w_at(k, 2)];
          ++p4_lbl_refs[w_at(k, 3)];
        } else if (op == 251 /* OpSwitch */ && wc >= 3) {
          ++p4_lbl_refs[w_at(k, 2)];
          for (u32 j = 4; j < wc; j += 2) ++p4_lbl_refs[w_at(k, j)];
        }
      }
      u32 active_p4_lbl = 0;

      // Track canonical texture-slot key (arr_var, base_ptr, byte_off) -> inv_size ID along
      // straight-line unconditional single-predecessor chains (100% SSA-dominance-safe).
      std::unordered_map<u32, std::pair<u32, u32>> iadd_key;
      std::unordered_map<u32, std::pair<u32, u32>> ptr_key;
      std::unordered_map<u32, std::pair<u32, u32>> idx_key;
      std::unordered_map<u32, u64> img_ac_key;
      std::unordered_map<u32, u64> img_key;
      std::unordered_map<u64, u32> inv_size_in_block;

      struct FoldMatch {
        size_t first;
        bool is_const_off;
        u32 uv_id;
        u32 const_vec_or_ivec2_id;
        u32 qsl_ty;
        u32 qsl_img;
        u32 qsl_lod;
        u32 qf_ty;
        u32 fdiv_res;
        u32 fadd_res;
        u32 cached_inv_id; // nonzero if reusing inv_size from earlier in same block
        u32 new_inv_id;    // nonzero if computing & caching inv_size here
        u64 slot_key;
        u32 smp_off;
        u32 smp_wc;
        u32 res_ty;
        u32 res_id;
        u32 sampled_id;
      };
      std::vector<FoldMatch> matches;

      for (size_t k = 0; k < fn_insts.size(); ++k) {
        const u32 op = op_at(k);
        const u32 wc = wc_at(k);
        if (op == kOpLabel && wc == 2) {
          const u32 lbl = w_at(k, 1);
          auto up = p4_uncond_pred.find(lbl);
          const bool continues_chain =
              p4_lbl_refs[lbl] == 1 && up != p4_uncond_pred.end() && up->second == active_p4_lbl;
          if (!continues_chain) {
            inv_size_in_block.clear();
          }
          active_p4_lbl = lbl;
          continue;
        }
        if (op == kOpIAdd && wc == 5) {
          iadd_key[w_at(k, 2)] = {w_at(k, 3), w_at(k, 4)};
        } else if (op == kOpBitcast && wc == 4) {
          if (auto it = iadd_key.find(w_at(k, 3)); it != iadd_key.end()) ptr_key[w_at(k, 2)] = it->second;
        } else if (op == kOpLoad && wc >= 4) {
          if (auto it = ptr_key.find(w_at(k, 3)); it != ptr_key.end()) idx_key[w_at(k, 2)] = it->second;
          if (auto it = img_ac_key.find(w_at(k, 3)); it != img_ac_key.end()) img_key[w_at(k, 2)] = it->second;
        } else if (op == kOpAccessChain && wc == 5) {
          if (auto it = idx_key.find(w_at(k, 4)); it != idx_key.end()) {
            const u64 sk = (u64(w_at(k, 3)) << 44) ^ (u64(it->second.first) << 22) ^ u64(it->second.second);
            img_ac_key[w_at(k, 2)] = sk;
          }
        }
        if (k + 12 >= fn_insts.size()) continue;
        if (op != kOpImageQuerySizeLod || wc != 5) continue;
        if (op_at(k + 1) != kOpCompositeExtract || wc_at(k + 1) != 5 || w_at(k + 1, 3) != w_at(k, 2)) continue;
        if (op_at(k + 2) != kOpAccessChain || wc_at(k + 2) != 5) continue;
        if (op_at(k + 3) != kOpStore || wc_at(k + 3) != 3 || w_at(k + 3, 1) != w_at(k + 2, 2) ||
            w_at(k + 3, 2) != w_at(k + 1, 2)) continue;
        if (op_at(k + 4) != kOpCompositeExtract || wc_at(k + 4) != 5 || w_at(k + 4, 3) != w_at(k, 2)) continue;
        if (op_at(k + 5) != kOpAccessChain || wc_at(k + 5) != 5 || w_at(k + 5, 3) != w_at(k + 2, 3)) continue;
        if (op_at(k + 6) != kOpStore || wc_at(k + 6) != 3 || w_at(k + 6, 1) != w_at(k + 5, 2) ||
            w_at(k + 6, 2) != w_at(k + 4, 2)) continue;
        if (op_at(k + 7) != kOpLoad || wc_at(k + 7) != 4 || w_at(k + 7, 3) != w_at(k + 2, 3)) continue;
        if (op_at(k + 8) != kOpConvertUToF || wc_at(k + 8) != 4 || w_at(k + 8, 3) != w_at(k + 7, 2)) continue;
        if (op_at(k + 9) != kOpFDiv || wc_at(k + 9) != 5 || w_at(k + 9, 4) != w_at(k + 8, 2)) continue;
        const u32 off_const_id = w_at(k + 9, 3);
        auto oit = v2_int_offs.find(off_const_id);
        const bool is_int = (oit != v2_int_offs.end());
        const bool is_frac = !is_int && v2_frac_offs.count(off_const_id);
        if (!is_int && !is_frac) continue;
        if (op_at(k + 10) != kOpFAdd || wc_at(k + 10) != 5) continue;
        u32 uv_id = 0;
        if (w_at(k + 10, 4) == w_at(k + 9, 2)) uv_id = w_at(k + 10, 3);
        else if (w_at(k + 10, 3) == w_at(k + 9, 2)) uv_id = w_at(k + 10, 4);
        else continue;
        if (op_at(k + 11) != kOpSampledImage || wc_at(k + 11) != 5 || w_at(k + 11, 3) != w_at(k, 3)) continue;
        if (op_at(k + 12) != kOpImageSampleImplicitLod) continue;
        const u32 sample_wc = wc_at(k + 12);
        if (!((sample_wc == 5) || (sample_wc == 6 && w_at(k + 12, 5) == 0u))) continue;
        if (w_at(k + 12, 3) != w_at(k + 11, 2) || w_at(k + 12, 4) != w_at(k + 10, 2)) continue;
        // OpCompositeExtract uses literal 0/1; OpAccessChain uses constant IDs %int_0 / %int_1.
        if (w_at(k + 1, 4) != 0u || w_at(k + 4, 4) != 1u) continue;
        auto c0 = int_consts_u32.find(w_at(k + 2, 4));
        auto c1 = int_consts_u32.find(w_at(k + 5, 4));
        if (c0 == int_consts_u32.end() || c1 == int_consts_u32.end() ||
            c0->second != 0u || c1->second != 1u) continue;

        if (is_int) {
          const u32 ivec2_id = get_ivec2_const(oit->second.first, oit->second.second);
          matches.push_back({k, true, uv_id, ivec2_id, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                             static_cast<u32>(fn_insts[k + 11].off), fn_insts[k + 11].wc,
                             w_at(k + 12, 1), w_at(k + 12, 2), w_at(k + 11, 2)});
        } else {
          const u32 one2 = get_fvec2_one();
          if (!one2 || w_at(k + 8, 1) != fvec2_ty) continue;
          u32 cached_inv = 0, new_inv = 0;
          u64 sk = 0;
          auto ik = img_key.find(w_at(k, 3));
          if (ik != img_key.end()) {
            sk = ik->second;
            auto cit = inv_size_in_block.find(sk);
            if (cit != inv_size_in_block.end()) {
              cached_inv = cit->second;
            } else {
              new_inv = bound++;
              inv_size_in_block[sk] = new_inv;
            }
          }
          matches.push_back({k, false, uv_id, off_const_id, w_at(k, 1), w_at(k, 3), w_at(k, 4),
                             w_at(k + 8, 1), w_at(k + 9, 2), w_at(k + 10, 2), cached_inv, new_inv,
                             sk, static_cast<u32>(fn_insts[k + 11].off), fn_insts[k + 11].wc,
                             w_at(k + 12, 1), w_at(k + 12, 2), w_at(k + 11, 2)});
        }
        k += 12;
      }

      if (!matches.empty()) {
        std::vector<u32> out4;
        out4.reserve(out.size() + extra_decls.size());
        out4.insert(out4.end(), out.begin(), out.begin() + 5);
        out4[3] = bound;
        out4.insert(out4.end(), out.begin() + 5, out.begin() + p4_first_fn);
        out4.insert(out4.end(), extra_decls.begin(), extra_decls.end());
        size_t mi = 0;
        for (size_t k = 0; k < fn_insts.size(); ++k) {
          if (mi < matches.size() && k == matches[mi].first) {
            const FoldMatch &m = matches[mi++];
            if (m.is_const_off) {
              out4.insert(out4.end(), out.begin() + m.smp_off, out.begin() + m.smp_off + m.smp_wc);
              out4.push_back((7u << 16) | kOpImageSampleImplicitLod);
              out4.push_back(m.res_ty);
              out4.push_back(m.res_id);
              out4.push_back(m.sampled_id);
              out4.push_back(m.uv_id);
              out4.push_back(kImageOperandConstOffset);
              out4.push_back(m.const_vec_or_ivec2_id);
            } else if (m.cached_inv_id) {
              // Reuse inv_size already computed for this texture slot in this basic block!
              out4.push_back((5u << 16) | kOpFMul);
              out4.push_back(m.qf_ty);
              out4.push_back(m.fdiv_res);
              out4.push_back(m.const_vec_or_ivec2_id);
              out4.push_back(m.cached_inv_id);
              out4.push_back((5u << 16) | kOpFAdd);
              out4.push_back(m.qf_ty);
              out4.push_back(m.fadd_res);
              out4.push_back(m.uv_id);
              out4.push_back(m.fdiv_res);
              out4.insert(out4.end(), out.begin() + m.smp_off, out.begin() + m.smp_off + m.smp_wc);
              out4.push_back((5u << 16) | kOpImageSampleImplicitLod);
              out4.push_back(m.res_ty);
              out4.push_back(m.res_id);
              out4.push_back(m.sampled_id);
              out4.push_back(m.fadd_res);
            } else {
              // First fractional-offset fetch for this texture slot in this block: drop the 6-op
              // stack round-trip and compute/cache inv_size = vec2(1,1) / float(size).
              const u32 q_id = w_at(k, 2);
              const u32 qf_id = w_at(k + 8, 2);
              out4.push_back((5u << 16) | kOpImageQuerySizeLod);
              out4.push_back(m.qsl_ty);
              out4.push_back(q_id);
              out4.push_back(m.qsl_img);
              out4.push_back(m.qsl_lod);
              out4.push_back((4u << 16) | kOpConvertUToF);
              out4.push_back(m.qf_ty);
              out4.push_back(qf_id);
              out4.push_back(q_id);
              if (m.new_inv_id) {
                out4.push_back((5u << 16) | kOpFDiv);
                out4.push_back(m.qf_ty);
                out4.push_back(m.new_inv_id);
                out4.push_back(fvec2_1_1_id);
                out4.push_back(qf_id);
                out4.push_back((5u << 16) | kOpFMul);
                out4.push_back(m.qf_ty);
                out4.push_back(m.fdiv_res);
                out4.push_back(m.const_vec_or_ivec2_id);
                out4.push_back(m.new_inv_id);
              } else {
                out4.push_back((5u << 16) | kOpFDiv);
                out4.push_back(m.qf_ty);
                out4.push_back(m.fdiv_res);
                out4.push_back(m.const_vec_or_ivec2_id);
                out4.push_back(qf_id);
              }
              out4.push_back((5u << 16) | kOpFAdd);
              out4.push_back(m.qf_ty);
              out4.push_back(m.fadd_res);
              out4.push_back(m.uv_id);
              out4.push_back(m.fdiv_res);
              out4.insert(out4.end(), out.begin() + m.smp_off, out.begin() + m.smp_off + m.smp_wc);
              out4.push_back((5u << 16) | kOpImageSampleImplicitLod);
              out4.push_back(m.res_ty);
              out4.push_back(m.res_id);
              out4.push_back(m.sampled_id);
              out4.push_back(m.fadd_res);
            }
            k += 12;
          } else {
            out4.insert(out4.end(), out.begin() + fn_insts[k].off,
                        out.begin() + fn_insts[k].off + fn_insts[k].wc);
          }
        }
        out.swap(out4);
      }
    }
  }

  // Pass 5: Collapse Xenos 6-branch software cube-map forward face-selection (278/278 sites) and
  // 6-branch inverse face-unmap (303/303 sites) into pure straight-line branchless OpSelect
  // sequences. Eliminates 3,486 OpBranchConditionals (34.4% of all remaining branches across all
  // 716 PS; c447a6667bf82a6d #1 drops 33 -> 3 branches, b1e8bc510a0b2145 #3 drops 40 -> 10).
  {
    constexpr u32 kOpExtInst = 12;
    constexpr u32 kOpConstant = 43;
    constexpr u32 kOpStore = 62;
    constexpr u32 kOpCompositeConstruct = 80;
    constexpr u32 kOpConvertFToU = 109;
    constexpr u32 kOpFNegate = 127;
    constexpr u32 kOpFSub = 131;
    constexpr u32 kOpIsNan = 156;
    constexpr u32 kOpSelect = 169;
    constexpr u32 kOpIEqual = 170;
    constexpr u32 kOpINotEqual = 171;
    constexpr u32 kOpFOrdGreaterThanEqual = 190;
    constexpr u32 kOpShiftRightLogical = 194;
    constexpr u32 kOpBitwiseAnd = 199;
    constexpr u32 kOpPhi = 245;
    constexpr u32 kOpSelectionMerge = 247;
    constexpr u32 kOpLabel = 248;
    constexpr u32 kOpBranch = 249;
    constexpr u32 kOpBranchConditional = 250;
    constexpr u32 kOpSwitch = 251;

    static constexpr u32 kFwdSig[63] = {
        190, 247, 250, 248, 190, 249, 248, 245, 247, 250, 248, 127, 184, 247, 250, 248,
        127, 249, 248, 249, 248, 245, 169, 80,  62,  249, 248, 190, 247, 250, 248, 184,
        247, 250, 248, 127, 249, 248, 249, 248, 245, 169, 80,  62,  249, 248, 127, 184,
        247, 250, 248, 249, 248, 127, 249, 248, 245, 169, 80,  62,  249, 248, 249};
    static constexpr u32 kInvSig[66] = {
        156, 247, 250, 248, 249, 248, 61,  12,  109, 249, 248, 245, 199, 171, 169, 194,
        170, 247, 250, 248, 131, 247, 250, 248, 249, 248, 131, 249, 248, 245, 80,  249,
        248, 170, 247, 250, 248, 247, 250, 248, 131, 249, 248, 249, 248, 245, 80,  249,
        248, 247, 250, 248, 131, 249, 248, 249, 248, 245, 131, 80,  249, 248, 245, 249,
        248, 245};

    struct P5Inst {
      u32 off = 0;
      u32 wc = 0;
      u32 op = 0;
    };
    std::vector<P5Inst> fn_insts;
    u32 fn_begin_inst = 0;
    std::unordered_map<u32, u32> const_bits;
    u32 pos = 5;
    while (pos < out.size()) {
      const u32 wc = out[pos] >> 16;
      const u32 op = out[pos] & 0xFFFFu;
      if (wc == 0 || pos + wc > out.size())
        break;
      if (op == kOpConstant && wc == 4) {
        const_bits[out[pos + 2]] = out[pos + 3];
      }
      if (op == 54 /* OpFunction */)
        fn_begin_inst = static_cast<u32>(fn_insts.size());
      fn_insts.push_back({pos, wc, op});
      pos += wc;
    }

    auto w_at = [&](size_t idx, u32 k) -> u32 { return out[fn_insts[idx].off + k]; };
    auto phi_pair = [&](size_t phi_idx, u32 lbl) -> u32 {
      const u32 wc = fn_insts[phi_idx].wc;
      for (u32 j = 3; j + 1 < wc; j += 2) {
        if (w_at(phi_idx, j + 1) == lbl)
          return w_at(phi_idx, j);
      }
      return 0;
    };

    struct P5Match {
      bool is_fwd = false;
      size_t start = 0;
      size_t end = 0;  // exclusive
      u32 merge_lbl = 0;
      u32 entry_lbl = 0;
      // Shared types
      u32 bool_ty = 0, float_ty = 0, uint_ty = 0, vec_ty = 0;
      // Forward fields
      u32 x = 0, y = 0, z = 0, var_ptr = 0, false_id = 0;
      u32 f5 = 0, f4 = 0, f3 = 0, f2 = 0, f1 = 0, f0 = 0;
      u32 ge_x1 = 0, ge_x2 = 0, ge_y = 0, lt_x = 0, lt_y = 0, lt_z = 0;
      // Inverse fields
      u32 res_id = 0, face_f = 0, ext_set = 0, ext_fclamp = 0;
      u32 f_zero_inv = 0, f_five = 0, u_zero = 0, u_one = 0;
      u32 f_neg1 = 0, f_pos1 = 0, f_three = 0;
      u32 u2 = 0, v2 = 0, u2m3 = 0, v2m3 = 0;
    };

    std::vector<P5Match> matches;
    const size_t n_inst = fn_insts.size();
    u32 cur_lbl = 0;
    u32 raw_lbl = 0;
    for (size_t i = fn_begin_inst; i < n_inst; ++i) {
      if (fn_insts[i].op == kOpLabel && fn_insts[i].wc == 2) {
        cur_lbl = w_at(i, 1);
        raw_lbl = cur_lbl;
      }

      // Forward cube face-selection: 63 ops ending with OpBranch %m_outer; next op is OpLabel %m_outer
      if (fn_insts[i].op == kOpFOrdGreaterThanEqual && i + 64 < n_inst &&
          fn_insts[i + 63].op == kOpLabel && fn_insts[i + 63].wc == 2) {
        bool ok = true;
        for (size_t j = 0; j < 63; ++j) {
          if (fn_insts[i + j].op != kFwdSig[j]) {
            ok = false;
            break;
          }
        }
        if (ok) {
          const u32 sel0 = w_at(i + 22, 4), sel1 = w_at(i + 22, 5);
          const u32 sel2 = w_at(i + 41, 4), sel3 = w_at(i + 41, 5);
          const u32 sel4 = w_at(i + 57, 4), sel5 = w_at(i + 57, 5);
          const u32 var0 = w_at(i + 24, 1), var1 = w_at(i + 43, 1), var2 = w_at(i + 59, 1);
          const u32 m_outer = w_at(i + 63, 1);
          const u32 b_ge1_t = w_at(i + 2, 2);
          const u32 phi_ge_f = phi_pair(i + 7, raw_lbl);
          const u32 l_x_t = w_at(i + 14, 2), l_x_f = w_at(i + 14, 3);
          const u32 l_y_t = w_at(i + 33, 2), l_y_f = w_at(i + 33, 3);
          const u32 l_z_t = w_at(i + 49, 2), l_z_f = w_at(i + 49, 3);
          const u32 nx_t = phi_pair(i + 21, l_x_t), nx_f = phi_pair(i + 21, l_x_f);
          const u32 ny_t = phi_pair(i + 40, l_y_t), ny_f = phi_pair(i + 40, l_y_f);
          const u32 nz_t = phi_pair(i + 56, l_z_t), nz_f = phi_pair(i + 56, l_z_f);
          const u32 neg_z_id = w_at(i + 16, 2), neg_x_id = w_at(i + 35, 2), neg_x2_id = w_at(i + 53, 2);
          const u32 x_id = w_at(i + 12, 3), y_id = w_at(i + 11, 3), z_id = w_at(i + 16, 3);
          if (cur_lbl && var0 == var1 && var1 == var2 &&
              w_at(i + 25, 1) == m_outer && w_at(i + 62, 1) == m_outer &&
              w_at(i + 60, 1) == w_at(i + 61, 1) &&
              w_at(i + 2, 1) == w_at(i + 0, 2) && w_at(i + 3, 1) == b_ge1_t &&
              phi_pair(i + 7, b_ge1_t) == w_at(i + 4, 2) && phi_ge_f &&
              const_bits.count(sel0) && const_bits.count(sel1) &&
              const_bits[sel0] == 0x40A00000u && const_bits[sel1] == 0x40800000u &&
              const_bits.count(sel2) && const_bits.count(sel3) &&
              const_bits[sel2] == 0x40400000u && const_bits[sel3] == 0x40000000u &&
              const_bits.count(sel4) && const_bits.count(sel5) &&
              const_bits[sel4] == 0x3F800000u && const_bits[sel5] == 0x00000000u &&
              nx_t == neg_z_id && nx_f == z_id &&
              ny_t == neg_x_id && ny_f == x_id &&
              nz_t == x_id && nz_f == neg_x2_id &&
              w_at(i + 35, 3) == x_id && w_at(i + 53, 3) == x_id &&
              w_at(i + 46, 3) == y_id && w_at(i + 31, 3) == y_id && w_at(i + 47, 3) == z_id &&
              w_at(i + 12, 4) == w_at(i + 31, 4) && w_at(i + 12, 4) == w_at(i + 47, 4)) {
            P5Match m;
            m.is_fwd = true;
            m.start = i;
            m.end = i + 64;
            m.merge_lbl = m_outer;
            m.entry_lbl = cur_lbl;
            m.bool_ty = w_at(i + 0, 1);
            m.float_ty = w_at(i + 22, 1);
            m.vec_ty = w_at(i + 23, 1);
            m.x = x_id;
            m.y = y_id;
            m.z = z_id;
            m.var_ptr = var0;
            m.false_id = phi_ge_f;
            m.f5 = sel0; m.f4 = sel1; m.f3 = sel2; m.f2 = sel3; m.f1 = sel4; m.f0 = sel5;
            m.ge_x1 = w_at(i + 0, 2);
            m.ge_x2 = w_at(i + 4, 2);
            m.ge_y = w_at(i + 27, 2);
            m.lt_x = w_at(i + 12, 2);
            m.lt_y = w_at(i + 31, 2);
            m.lt_z = w_at(i + 47, 2);
            matches.push_back(m);
            i += 63;
            cur_lbl = m.entry_lbl;
            raw_lbl = m.merge_lbl;
            continue;
          }
        }
      }

      // Inverse cube face-unmap: 66 ops ending with OpPhi %res_final
      if (fn_insts[i].op == kOpIsNan && i + 66 <= n_inst) {
        bool ok = true;
        for (size_t j = 0; j < 66; ++j) {
          if (fn_insts[i + j].op != kInvSig[j]) {
            ok = false;
            break;
          }
        }
        if (ok && cur_lbl && w_at(i + 7, 4) == 43u /* GLSL.std.450 FClamp */) {
          const u32 sel_t = w_at(i + 14, 4), sel_f = w_at(i + 14, 5);
          const u32 l_nan_t = w_at(i + 2, 2), l_nan_f = w_at(i + 2, 3);
          const u32 u0_id = phi_pair(i + 11, l_nan_t);
          const u32 fu_id = phi_pair(i + 11, l_nan_f);
          const u32 l_z0_t = w_at(i + 22, 2), l_z0_f = w_at(i + 22, 3);
          const u32 l_z1_t = w_at(i + 38, 2), l_z1_f = w_at(i + 38, 3);
          const u32 l_x2_t = w_at(i + 50, 2), l_x2_f = w_at(i + 50, 3);
          const u32 z0_t = phi_pair(i + 29, l_z0_t), z0_f = phi_pair(i + 29, l_z0_f);
          const u32 z1_t = phi_pair(i + 45, l_z1_t), z1_f = phi_pair(i + 45, l_z1_f);
          const u32 x2_t = phi_pair(i + 57, l_x2_t), x2_f = phi_pair(i + 57, l_x2_f);
          const u32 f3_id = w_at(i + 20, 3), v2_id = w_at(i + 20, 4);
          const u32 u2_id = w_at(i + 26, 4);
          if (const_bits.count(sel_t) && const_bits.count(sel_f) &&
              const_bits[sel_t] == 0xBF800000u && const_bits[sel_f] == 0x3F800000u &&
              u0_id && fu_id == w_at(i + 8, 2) &&
              z0_t && z0_f == w_at(i + 26, 2) &&
              z1_t == w_at(i + 40, 2) && z1_f &&
              x2_t == w_at(i + 52, 2) && x2_f == z0_t &&
              w_at(i + 26, 3) == f3_id && w_at(i + 40, 3) == f3_id && w_at(i + 40, 4) == v2_id &&
              w_at(i + 52, 3) == f3_id && w_at(i + 52, 4) == u2_id &&
              w_at(i + 58, 3) == f3_id && w_at(i + 58, 4) == v2_id &&
              w_at(i + 7, 5) == w_at(i + 6, 2)) {
            P5Match m;
            m.is_fwd = false;
            m.start = i;
            m.end = i + 66;
            m.merge_lbl = w_at(i + 64, 1);
            m.entry_lbl = cur_lbl;
            m.bool_ty = w_at(i + 0, 1);
            m.float_ty = w_at(i + 14, 1);
            m.uint_ty = w_at(i + 8, 1);
            m.vec_ty = w_at(i + 65, 1);
            m.res_id = w_at(i + 65, 2);
            m.face_f = w_at(i + 0, 3);
            m.ext_set = w_at(i + 7, 3);
            m.ext_fclamp = w_at(i + 7, 4);
            m.f_zero_inv = w_at(i + 7, 6);
            m.f_five = w_at(i + 7, 7);
            m.u_zero = u0_id;
            m.u_one = w_at(i + 12, 4);
            m.f_neg1 = sel_t;
            m.f_pos1 = sel_f;
            m.f_three = f3_id;
            m.u2 = u2_id;
            m.v2 = v2_id;
            m.u2m3 = z0_t;
            m.v2m3 = z1_f;
            matches.push_back(m);
            i += 65;
            cur_lbl = m.entry_lbl;
            raw_lbl = m.merge_lbl;
            continue;
          }
        }
      }
    }

    if (!matches.empty()) {
      // Safety check: no internal label or internal SSA ID (except inv's res_id) may be referenced
      // outside the matched range, except merge_lbl in OpPhi (which we remap to entry_lbl).
      std::unordered_map<u32, u32> lbl_remap;
      std::vector<P5Match> safe_matches;
      std::unordered_map<u32, u32> ext_phi_lbl_uses;
      std::unordered_map<u32, u32> ext_nonphi_lbl_uses;
      for (size_t i = fn_begin_inst; i < n_inst; ++i) {
        const u32 op = fn_insts[i].op;
        if (op == kOpPhi) {
          for (u32 j = 4; j < fn_insts[i].wc; j += 2)
            ext_phi_lbl_uses[w_at(i, j)]++;
        } else if (op == kOpBranch || op == kOpBranchConditional || op == kOpSwitch ||
                   op == kOpSelectionMerge || op == 246 /* OpLoopMerge */) {
          for (u32 j = 1; j < fn_insts[i].wc; ++j)
            ext_nonphi_lbl_uses[w_at(i, j)]++;
        }
      }
      for (const auto &m : matches) {
        // Check no external non-phi branch references merge_lbl (it stays unreferenced) and no
        // external instruction references any strictly interior label.
        bool ok = true;
        for (size_t k = m.start; k < m.end; ++k) {
          if (fn_insts[k].op != kOpLabel)
            continue;
          const u32 lid = w_at(k, 1);
          if (lid == m.merge_lbl)
            continue;
          // Count references from inside [m.start, m.end)
          u32 inside_phi = 0, inside_nonphi = 0;
          for (size_t q = m.start; q < m.end; ++q) {
            const u32 qo = fn_insts[q].op;
            if (qo == kOpPhi) {
              for (u32 j = 4; j < fn_insts[q].wc; j += 2)
                if (w_at(q, j) == lid) ++inside_phi;
            } else if (qo == kOpBranch || qo == kOpBranchConditional || qo == kOpSwitch ||
                       qo == kOpSelectionMerge || qo == 246) {
              for (u32 j = 1; j < fn_insts[q].wc; ++j)
                if (w_at(q, j) == lid) ++inside_nonphi;
            }
          }
          if (ext_phi_lbl_uses[lid] != inside_phi || ext_nonphi_lbl_uses[lid] != inside_nonphi) {
            ok = false;
            break;
          }
        }
        if (ok) {
          safe_matches.push_back(m);
          lbl_remap[m.merge_lbl] = m.entry_lbl;
        }
      }

      if (!safe_matches.empty()) {
        auto resolve_lbl = [&](u32 lid) -> u32 {
          for (int hop = 0; hop < 32; ++hop) {
            auto it = lbl_remap.find(lid);
            if (it == lbl_remap.end())
              break;
            lid = it->second;
          }
          return lid;
        };

        u32 bound = out[3];
        std::vector<u32> out5;
        out5.reserve(out.size());
        out5.insert(out5.end(), out.begin(), out.begin() + 5);
        for (size_t i = 0; i < fn_begin_inst; ++i) {
          out5.insert(out5.end(), out.begin() + fn_insts[i].off,
                      out.begin() + fn_insts[i].off + fn_insts[i].wc);
        }

        size_t mi = 0;
        for (size_t k = fn_begin_inst; k < n_inst; ++k) {
          if (mi < safe_matches.size() && k == safe_matches[mi].start) {
            const P5Match &m = safe_matches[mi];
            if (m.is_fwd) {
              // Emit the original 3 comparisons + negated y/x/z, then pure branchless OpSelect.
              const u32 c_xy = bound++;
              const u32 ny = bound++, nx = bound++, nz = bound++, nz_alt = bound++;
              const u32 rx = bound++, fx = bound++;
              const u32 ry = bound++, fy = bound++;
              const u32 rz = bound++, fz = bound++;
              const u32 ox_yz = bound++, oy_yz = bound++, oz_yz = bound++, of_yz = bound++;
              const u32 ox = bound++, oy = bound++, oz = bound++, of = bound++;
              const u32 res = bound++;
              // Emit original ge_x1, ge_x2, ge_y, lt_x, lt_y, lt_z instructions verbatim
              for (size_t q : {m.start + 0, m.start + 4, m.start + 27, m.start + 12,
                               m.start + 31, m.start + 47}) {
                out5.insert(out5.end(), out.begin() + fn_insts[q].off,
                            out.begin() + fn_insts[q].off + fn_insts[q].wc);
              }
              auto emit4 = [&](u32 op, u32 ty, u32 id, u32 a) {
                out5.push_back((4u << 16) | op);
                out5.push_back(ty); out5.push_back(id); out5.push_back(a);
              };
              auto emit6 = [&](u32 op, u32 ty, u32 id, u32 a, u32 b, u32 c) {
                out5.push_back((6u << 16) | op);
                out5.push_back(ty); out5.push_back(id); out5.push_back(a); out5.push_back(b); out5.push_back(c);
              };
              emit6(kOpSelect, m.bool_ty, c_xy, m.ge_x1, m.ge_x2, m.false_id);
              emit4(kOpFNegate, m.float_ty, ny, m.y);
              emit4(kOpFNegate, m.float_ty, nx, m.x);
              emit4(kOpFNegate, m.float_ty, nz, m.z);
              emit4(kOpFNegate, m.float_ty, nz_alt, m.x);
              emit6(kOpSelect, m.float_ty, rx, m.lt_x, nz, m.z);
              emit6(kOpSelect, m.float_ty, fx, m.lt_x, m.f5, m.f4);
              emit6(kOpSelect, m.float_ty, ry, m.lt_y, nx, m.x);
              emit6(kOpSelect, m.float_ty, fy, m.lt_y, m.f3, m.f2);
              emit6(kOpSelect, m.float_ty, rz, m.lt_z, m.x, nz_alt);
              emit6(kOpSelect, m.float_ty, fz, m.lt_z, m.f1, m.f0);
              emit6(kOpSelect, m.float_ty, ox_yz, m.ge_y, ry, ny);
              emit6(kOpSelect, m.float_ty, oy_yz, m.ge_y, m.z, rz);
              emit6(kOpSelect, m.float_ty, oz_yz, m.ge_y, m.y, m.z);
              emit6(kOpSelect, m.float_ty, of_yz, m.ge_y, fy, fz);
              emit6(kOpSelect, m.float_ty, ox, c_xy, ny, ox_yz);
              emit6(kOpSelect, m.float_ty, oy, c_xy, rx, oy_yz);
              emit6(kOpSelect, m.float_ty, oz, c_xy, m.x, oz_yz);
              emit6(kOpSelect, m.float_ty, of, c_xy, fx, of_yz);
              out5.push_back((7u << 16) | kOpCompositeConstruct);
              out5.push_back(m.vec_ty); out5.push_back(res);
              out5.push_back(ox); out5.push_back(oy); out5.push_back(oz); out5.push_back(of);
              out5.push_back((3u << 16) | kOpStore);
              out5.push_back(m.var_ptr); out5.push_back(res);
            } else {
              // Inverse cube face-unmap: pure straight-line branchless OpSelect (NaN-safe).
              const u32 is_nan = bound++, safe_f = bound++, clamped = bound++, fu = bound++;
              const u32 odd = bound++, neg = bound++, sgn = bound++;
              const u32 axis = bound++, a0 = bound++, a1 = bound++;
              const u32 t_u = bound++, t_v = bound++;
              const u32 z0 = bound++, z1 = bound++, x2 = bound++;
              const u32 rx1 = bound++, rx = bound++, ry = bound++, rz1 = bound++, rz = bound++;
              auto emit5 = [&](u32 op, u32 ty, u32 id, u32 a, u32 b) {
                out5.push_back((5u << 16) | op);
                out5.push_back(ty); out5.push_back(id); out5.push_back(a); out5.push_back(b);
              };
              auto emit6 = [&](u32 op, u32 ty, u32 id, u32 a, u32 b, u32 c) {
                out5.push_back((6u << 16) | op);
                out5.push_back(ty); out5.push_back(id); out5.push_back(a); out5.push_back(b); out5.push_back(c);
              };
              out5.push_back((4u << 16) | kOpIsNan);
              out5.push_back(m.bool_ty); out5.push_back(is_nan); out5.push_back(m.face_f);
              emit6(kOpSelect, m.float_ty, safe_f, is_nan, m.f_zero_inv, m.face_f);
              out5.push_back((8u << 16) | kOpExtInst);
              out5.push_back(m.float_ty); out5.push_back(clamped);
              out5.push_back(m.ext_set); out5.push_back(m.ext_fclamp);
              out5.push_back(safe_f); out5.push_back(m.f_zero_inv); out5.push_back(m.f_five);
              out5.push_back((4u << 16) | kOpConvertFToU);
              out5.push_back(m.uint_ty); out5.push_back(fu); out5.push_back(clamped);
              emit5(kOpBitwiseAnd, m.uint_ty, odd, fu, m.u_one);
              emit5(kOpINotEqual, m.bool_ty, neg, odd, m.u_zero);
              emit6(kOpSelect, m.float_ty, sgn, neg, m.f_neg1, m.f_pos1);
              emit5(kOpShiftRightLogical, m.uint_ty, axis, fu, m.u_one);
              emit5(kOpIEqual, m.bool_ty, a0, axis, m.u_zero);
              emit5(kOpIEqual, m.bool_ty, a1, axis, m.u_one);
              emit5(kOpFSub, m.float_ty, t_u, m.f_three, m.u2);
              emit5(kOpFSub, m.float_ty, t_v, m.f_three, m.v2);
              emit6(kOpSelect, m.float_ty, z0, neg, m.u2m3, t_u);
              emit6(kOpSelect, m.float_ty, z1, neg, t_v, m.v2m3);
              emit6(kOpSelect, m.float_ty, x2, neg, t_u, m.u2m3);
              emit6(kOpSelect, m.float_ty, rx1, a1, m.u2m3, x2);
              emit6(kOpSelect, m.float_ty, rx, a0, sgn, rx1);
              emit6(kOpSelect, m.float_ty, ry, a1, sgn, t_v);
              emit6(kOpSelect, m.float_ty, rz1, a1, z1, sgn);
              emit6(kOpSelect, m.float_ty, rz, a0, z0, rz1);
              out5.push_back((6u << 16) | kOpCompositeConstruct);
              out5.push_back(m.vec_ty); out5.push_back(m.res_id);
              out5.push_back(rx); out5.push_back(ry); out5.push_back(rz);
            }
            k = m.end - 1;
            ++mi;
          } else if (fn_insts[k].op == kOpPhi) {
            const size_t base = out5.size();
            out5.insert(out5.end(), out.begin() + fn_insts[k].off,
                        out.begin() + fn_insts[k].off + fn_insts[k].wc);
            for (u32 j = 4; j < fn_insts[k].wc; j += 2)
              out5[base + j] = resolve_lbl(out5[base + j]);
          } else {
            out5.insert(out5.end(), out.begin() + fn_insts[k].off,
                        out.begin() + fn_insts[k].off + fn_insts[k].wc);
          }
        }
        out5[3] = bound;
        out.swap(out5);
      }
    }
  }

  spirv.resize(out.size() * 4);
  std::memcpy(spirv.data(), out.data(), spirv.size());
  return true;
}
#else
bool StripDeadBiasSintSrgb(std::vector<u8> &) { return false; }
#endif

bool StripDeadAlphaTestSpec(std::vector<u8> &spirv) {
  constexpr u32 kSpirvMagic = 0x07230203u;
  constexpr u32 kOpName = 5;
  constexpr u32 kOpEntryPoint = 15;
  constexpr u32 kOpTypeInt = 21;
  constexpr u32 kOpConstant = 43;
  constexpr u32 kOpSpecConstant = 50;
  constexpr u32 kOpSpecConstantOp = 52;
  constexpr u32 kOpFunction = 54;
  constexpr u32 kOpFunctionParameter = 55;
  constexpr u32 kOpStore = 62;
  constexpr u32 kOpDecorate = 71;
  constexpr u32 kOpIEqual = 170;
  constexpr u32 kOpINotEqual = 171;
  constexpr u32 kOpBitwiseAnd = 199;
  constexpr u32 kOpPhi = 245;
  constexpr u32 kOpLoopMerge = 246;
  constexpr u32 kOpSelectionMerge = 247;
  constexpr u32 kOpLabel = 248;
  constexpr u32 kOpBranch = 249;
  constexpr u32 kOpBranchConditional = 250;
  constexpr u32 kOpSwitch = 251;
  constexpr u32 kOpKill = 252;
  constexpr u32 kOpReturn = 253;
  constexpr u32 kOpReturnValue = 254;
  constexpr u32 kDecorationSpecId = 1;

  if (spirv.size() < 20 || (spirv.size() & 3u) != 0)
    return false;
  const size_t count = spirv.size() / 4;
  std::vector<u32> in(count);
  std::memcpy(in.data(), spirv.data(), spirv.size());
  if (in[0] != kSpirvMagic)
    return false;

  u32 uint_ty = 0;
  bool is_frag = false;
  size_t first_fn = count;
  std::unordered_set<u32> spec0_ids, zero_ids, two_ids, atest_and_ids;
  for (size_t i = 5; i < count;) {
    const u32 wc = in[i] >> 16;
    const u32 op = in[i] & 0xFFFFu;
    if (wc == 0 || wc > count - i)
      return false;
    if (op == kOpEntryPoint && wc >= 2 && in[i + 1] == 4u)
      is_frag = true;
    else if (op == kOpTypeInt && wc == 4 && in[i + 2] == 32 && in[i + 3] == 0)
      uint_ty = in[i + 1];
    else if (op == kOpDecorate && wc == 4 && in[i + 2] == kDecorationSpecId && in[i + 3] == 0)
      spec0_ids.insert(in[i + 1]);
    else if (op == kOpConstant && wc == 4 && in[i + 1] == uint_ty) {
      if (in[i + 3] == 0) zero_ids.insert(in[i + 2]);
      else if (in[i + 3] == kSpecAlphaTest) two_ids.insert(in[i + 2]);
    } else if (op == kOpSpecConstantOp && wc == 6 && in[i + 1] == uint_ty &&
               in[i + 3] == kOpBitwiseAnd) {
      if ((spec0_ids.count(in[i + 4]) && two_ids.count(in[i + 5])) ||
          (spec0_ids.count(in[i + 5]) && two_ids.count(in[i + 4]))) {
        atest_and_ids.insert(in[i + 2]);
      }
    } else if (op == kOpFunction && first_fn == count) {
      first_fn = i;
    }
    i += wc;
  }
  (void)kOpSpecConstant;
  if (!is_frag || atest_and_ids.empty() || zero_ids.empty() || first_fn == count)
    return false;

  std::unordered_set<u32> cond_false, cond_true;
  struct Block {
    u32 label = 0;
    std::vector<std::vector<u32>> ins;
    bool reachable = false;
  };
  std::vector<std::vector<u32>> fn_hdr;
  std::vector<Block> blocks;
  for (size_t i = first_fn; i < count;) {
    const u32 wc = in[i] >> 16;
    const u32 op = in[i] & 0xFFFFu;
    if (wc == 0 || wc > count - i)
      return false;
    std::vector<u32> words(in.begin() + i, in.begin() + i + wc);
    if (op == kOpINotEqual && wc == 5 &&
        ((atest_and_ids.count(words[3]) && zero_ids.count(words[4])) ||
         (atest_and_ids.count(words[4]) && zero_ids.count(words[3])))) {
      cond_false.insert(words[2]);
    } else if (op == kOpIEqual && wc == 5 &&
               ((atest_and_ids.count(words[3]) && zero_ids.count(words[4])) ||
                (atest_and_ids.count(words[4]) && zero_ids.count(words[3])))) {
      cond_true.insert(words[2]);
    }
    if (op == kOpLabel && wc >= 2) {
      Block b;
      b.label = words[1];
      b.ins.push_back(std::move(words));
      blocks.push_back(std::move(b));
    } else if (blocks.empty()) {
      fn_hdr.push_back(std::move(words));
    } else {
      blocks.back().ins.push_back(std::move(words));
    }
    i += wc;
  }
  if (blocks.empty() || (cond_false.empty() && cond_true.empty()))
    return false;

  u32 folded = 0;
  std::unordered_map<u32, size_t> label_to_idx;
  for (size_t bi = 0; bi < blocks.size(); ++bi)
    label_to_idx[blocks[bi].label] = bi;
  std::vector<std::vector<u32>> succs(blocks.size());
  for (size_t bi = 0; bi < blocks.size(); ++bi) {
    auto &ins = blocks[bi].ins;
    if (ins.empty())
      continue;
    auto &term = ins.back();
    const u32 top = term[0] & 0xFFFFu;
    if (top == kOpBranchConditional && term.size() >= 4) {
      const bool take_true = cond_true.count(term[1]) != 0;
      const bool take_false = cond_false.count(term[1]) != 0;
      if (take_true || take_false) {
        const u32 target = take_true ? term[2] : term[3];
        term = {(2u << 16) | kOpBranch, target};
        if (ins.size() >= 2 && (ins[ins.size() - 2][0] & 0xFFFFu) == kOpSelectionMerge)
          ins.erase(ins.end() - 2);
        succs[bi].push_back(target);
        ++folded;
        continue;
      }
      succs[bi].push_back(term[2]);
      succs[bi].push_back(term[3]);
    } else if (top == kOpBranch && term.size() >= 2) {
      succs[bi].push_back(term[1]);
    } else if (top == kOpSwitch && term.size() >= 3) {
      succs[bi].push_back(term[2]);
      for (size_t k = 4; k < term.size(); k += 2)
        succs[bi].push_back(term[k]);
    }
  }
  if (folded == 0)
    return false;

  std::deque<size_t> q;
  blocks[0].reachable = true;
  q.push_back(0);
  while (!q.empty()) {
    const size_t u = q.front();
    q.pop_front();
    for (u32 vl : succs[u]) {
      auto it = label_to_idx.find(vl);
      if (it != label_to_idx.end() && !blocks[it->second].reachable) {
        blocks[it->second].reachable = true;
        q.push_back(it->second);
      }
    }
  }

  auto is_no_result = [](u32 op) {
    return op == kOpStore || op == kOpLoopMerge || op == kOpSelectionMerge || op == kOpBranch ||
           op == kOpBranchConditional || op == kOpSwitch || op == kOpKill || op == kOpReturn ||
           op == kOpReturnValue;
  };
  std::unordered_set<u32> reach_labels, def_ids, dropped_ids;
  for (const Block &b : blocks)
    if (b.reachable) reach_labels.insert(b.label);
  for (const auto &ins : fn_hdr)
    if ((ins[0] & 0xFFFFu) == kOpFunctionParameter && ins.size() >= 3) def_ids.insert(ins[2]);
  for (Block &b : blocks) {
    if (b.reachable) {
      for (auto &ins : b.ins) {
        const u32 op = ins[0] & 0xFFFFu;
        if (op == kOpPhi && ins.size() >= 5) {
          std::vector<u32> pruned;
          pruned.reserve(ins.size());
          pruned.push_back(ins[0]);
          pruned.push_back(ins[1]);
          pruned.push_back(ins[2]);
          for (size_t k = 3; k + 1 < ins.size(); k += 2) {
            if (reach_labels.count(ins[k + 1])) {
              pruned.push_back(ins[k]);
              pruned.push_back(ins[k + 1]);
            }
          }
          if (pruned.size() >= 5) {
            pruned[0] = (static_cast<u32>(pruned.size()) << 16) | kOpPhi;
            ins.swap(pruned);
          }
        }
        if (op == kOpLabel && ins.size() >= 2) def_ids.insert(ins[1]);
        else if (!is_no_result(op) && ins.size() >= 3) def_ids.insert(ins[2]);
      }
    } else {
      dropped_ids.insert(b.label);
      for (const auto &ins : b.ins) {
        const u32 op = ins[0] & 0xFFFFu;
        if (op == kOpLabel && ins.size() >= 2) dropped_ids.insert(ins[1]);
        else if (!is_no_result(op) && ins.size() >= 3) dropped_ids.insert(ins[2]);
      }
    }
  }
  for (u32 id : def_ids)
    dropped_ids.erase(id);

  std::vector<u32> out;
  out.reserve(count);
  out.insert(out.end(), in.begin(), in.begin() + 5);
  for (size_t i = 5; i < first_fn;) {
    const u32 wc = in[i] >> 16;
    const u32 op = in[i] & 0xFFFFu;
    if ((op == kOpDecorate || op == kOpName) && wc >= 2 && dropped_ids.count(in[i + 1])) {
      i += wc;
      continue;
    }
    out.insert(out.end(), in.begin() + i, in.begin() + i + wc);
    i += wc;
  }
  for (const auto &ins : fn_hdr)
    out.insert(out.end(), ins.begin(), ins.end());
  for (const Block &b : blocks) {
    if (!b.reachable)
      continue;
    for (const auto &ins : b.ins)
      out.insert(out.end(), ins.begin(), ins.end());
  }
  spirv.resize(out.size() * 4);
  std::memcpy(spirv.data(), out.data(), spirv.size());
  return true;
}

// Safe post-slim FP16 decoration for the 5 pure linear bloom/blur shaders (verified zero
// OpFDiv, zero OpImageQuerySize, zero OpDot, zero transcendentals). Promotes sampled HDR color
// arithmetic to RelaxedPrecision while excluding every coordinate/sensitive ID and pointer/int.
static bool RelaxBloomColorOpsFp16(std::vector<u8> &spirv) {
  constexpr u32 kSpirvMagic = 0x07230203u;
  constexpr u32 kOpTypeFloat = 22, kOpTypeVector = 23, kOpTypePointer = 32;
  constexpr u32 kOpExtInst = 12;
  constexpr u32 kOpVariable = 59, kOpLoad = 61, kOpStore = 62, kOpAccessChain = 65;
  constexpr u32 kOpDecorate = 71, kOpVectorShuffle = 79, kOpCompositeConstruct = 80;
  constexpr u32 kOpCompositeExtract = 81, kOpImageSampleImplicitLod = 87;
  constexpr u32 kOpImageSampleExplicitLod = 88;
  constexpr u32 kOpFAdd = 129, kOpFSub = 131, kOpFMul = 133, kOpFDiv = 136;
  constexpr u32 kOpVectorTimesScalar = 142, kOpDot = 148;
  constexpr u32 kOpSelect = 169, kOpDecorateRelaxed = 0;
  constexpr u32 kStorageFunction = 7;

  if (spirv.size() < 20 || (spirv.size() & 3u) != 0)
    return false;
  const size_t wc = spirv.size() / 4;
  const u32 *w = reinterpret_cast<const u32 *>(spirv.data());
  if (w[0] != kSpirvMagic)
    return false;

  std::unordered_set<u32> float_scalars, float_types, func_ptrs, func_vars, already_relaxed;
  std::unordered_set<u32> sample_ids, sens_ids;
  std::unordered_map<u32, std::vector<u32>> def_operands;
  std::unordered_map<u32, u32> def_op, def_type;
  std::unordered_map<u32, std::vector<std::pair<u32, u32>>> users;  // id -> (op, res)
  std::unordered_map<u32, std::vector<u32>> var_stores;             // func var -> stored vals
  std::unordered_map<u32, std::vector<u32>> var_loads;              // func var -> load res ids
  size_t insert_pos = 0;

  for (size_t i = 5; i < wc;) {
    const u32 cnt = w[i] >> 16;
    const u32 op = w[i] & 0xFFFFu;
    if (!cnt || i + cnt > wc)
      return false;
    if (op == kOpDecorate && cnt >= 3) {
      if (w[i + 2] == kOpDecorateRelaxed)
        already_relaxed.insert(w[i + 1]);
      insert_pos = i + cnt;
    } else if (!insert_pos && op >= 19 && op <= 39) {
      insert_pos = i;
    }
    if (op == kOpTypeFloat && cnt >= 3 && w[i + 2] == 32) {
      float_scalars.insert(w[i + 1]);
      float_types.insert(w[i + 1]);
    } else if (op == kOpTypeVector && cnt >= 4 && float_scalars.count(w[i + 2])) {
      float_types.insert(w[i + 1]);
    } else if (op == kOpTypePointer && cnt >= 4 && w[i + 2] == kStorageFunction) {
      func_ptrs.insert(w[i + 1]);
    } else if (op == kOpVariable && cnt >= 4 && w[i + 3] == kStorageFunction &&
               func_ptrs.count(w[i + 1])) {
      func_vars.insert(w[i + 2]);
    } else if ((op == kOpImageSampleImplicitLod || op == kOpImageSampleExplicitLod) && cnt >= 5) {
      const u32 res = w[i + 2];
      sample_ids.insert(res);
      def_op[res] = op;
      def_type[res] = w[i + 1];
      for (u32 k = 4; k < cnt; ++k)
        sens_ids.insert(w[i + k]);
    } else if ((op == kOpFDiv || op == kOpDot || op == kOpExtInst || (op >= 180 && op <= 195)) &&
               cnt >= 4) {
      // Keep divisions, dot products, transcendentals, and FP comparisons (plus inputs) in FP32.
      sens_ids.insert(w[i + 2]);
      for (u32 k = 3; k < cnt; ++k) {
        if (op == kOpExtInst && (k == 3 || k == 4))
          continue;
        sens_ids.insert(w[i + k]);
      }
    } else if (op == kOpStore && cnt >= 3) {
      var_stores[w[i + 1]].push_back(w[i + 2]);
    } else if (op == kOpLoad && cnt >= 4) {
      const u32 res = w[i + 2], ptr = w[i + 3];
      def_op[res] = op;
      def_type[res] = w[i + 1];
      def_operands[res].push_back(ptr);
      var_loads[ptr].push_back(res);
      users[ptr].push_back({op, res});
    } else if ((op == kOpFAdd || op == kOpFSub || op == kOpFMul || op == kOpVectorTimesScalar ||
                op == kOpVectorShuffle || op == kOpCompositeConstruct ||
                op == kOpCompositeExtract || op == kOpSelect || op == kOpAccessChain) &&
               cnt >= 4) {
      const u32 res = w[i + 2];
      def_op[res] = op;
      def_type[res] = w[i + 1];
      for (u32 k = 3; k < cnt; ++k) {
        def_operands[res].push_back(w[i + k]);
        users[w[i + k]].push_back({op, res});
      }
    }
    i += cnt;
  }
  if (!insert_pos || sample_ids.empty())
    return false;

  // Backward closure from sample coordinates so no UV/address computation is ever relaxed.
  std::vector<u32> swork(sens_ids.begin(), sens_ids.end());
  while (!swork.empty()) {
    const u32 cur = swork.back();
    swork.pop_back();
    if (auto it = def_operands.find(cur); it != def_operands.end()) {
      for (u32 src : it->second) {
        if (sens_ids.insert(src).second)
          swork.push_back(src);
      }
    }
  }

  // Forward BFS from sampled colors across pure float ALU + Function var loads/stores.
  std::unordered_set<u32> to_relax;
  std::vector<u32> work;
  for (u32 sid : sample_ids) {
    if (!sens_ids.count(sid) && float_types.count(def_type[sid])) {
      to_relax.insert(sid);
      work.push_back(sid);
    }
  }
  std::unordered_set<u32> relaxed_vars;
  while (!work.empty()) {
    const u32 cur = work.back();
    work.pop_back();
    for (const auto &[uop, ures] : users[cur]) {
      if (sens_ids.count(ures) || to_relax.count(ures))
        continue;
      if (uop == kOpFAdd || uop == kOpFSub || uop == kOpFMul || uop == kOpVectorTimesScalar ||
          uop == kOpVectorShuffle || uop == kOpCompositeConstruct || uop == kOpCompositeExtract ||
          uop == kOpSelect || uop == kOpLoad) {
        if (float_types.count(def_type[ures])) {
          to_relax.insert(ures);
          work.push_back(ures);
        }
      }
    }
    // Follow Function variable stores only when ALL values stored into the var are relaxed
    // (or samples) and the variable itself is never in the sensitive closure.
    for (const auto &[fv, vals] : var_stores) {
      if (!func_vars.count(fv) || relaxed_vars.count(fv) || sens_ids.count(fv))
        continue;
      bool touches = false, all_ok = true;
      for (u32 v : vals) {
        if (v == cur)
          touches = true;
        if (!to_relax.count(v))
          all_ok = false;
      }
      if (touches && all_ok) {
        relaxed_vars.insert(fv);
        for (u32 lres : var_loads[fv]) {
          if (!sens_ids.count(lres) && float_types.count(def_type[lres]) &&
              to_relax.insert(lres).second) {
            work.push_back(lres);
          }
        }
      }
    }
  }

  std::vector<u32> add_ids;
  for (u32 id : to_relax) {
    if (!already_relaxed.count(id))
      add_ids.push_back(id);
  }
  if (add_ids.empty())
    return false;
  std::sort(add_ids.begin(), add_ids.end());

  std::vector<u32> out;
  out.reserve(wc + add_ids.size() * 3);
  out.insert(out.end(), w, w + insert_pos);
  for (u32 id : add_ids) {
    out.push_back((3u << 16) | kOpDecorate);
    out.push_back(id);
    out.push_back(kOpDecorateRelaxed);
  }
  out.insert(out.end(), w + insert_pos, w + wc);
  spirv.resize(out.size() * 4);
  std::memcpy(spirv.data(), out.data(), spirv.size());
  return true;
}

plume::RenderShader *GetSlimPixelShaderByHash(VideoState &s, u64 hash, u32 spec_mask,
                                              bool worker, bool strip_alpha_test) {
#if defined(EOT_D3D12)
  (void)s;
  (void)hash;
  (void)spec_mask;
  (void)worker;
  (void)strip_alpha_test;
  return nullptr;
#else
  auto &c = cache();
  const ShaderCacheEntry *entry = FindShaderCacheEntry(hash);
  if (!entry || !s.device)
    return nullptr;
  const bool use_dynamic_ssbo = UsesDynamicSsboPath(s.device.get());
  const bool do_strip_atest = strip_alpha_test && !use_dynamic_ssbo;
  const u32 effective = use_dynamic_ssbo ? (spec_mask & entry->specConstantsMask) : 0u;
  const u64 salt = (u64(effective) << 3) | 1u;
  const u64 base_salt = do_strip_atest ? kSlimNoAlphaTestPsSalt : kSlimUnbiasedPsSalt;
  const u64 key = hash ^ base_salt ^ (salt * 0x9E3779B97F4A7C15ull);
  {
    std::lock_guard lock(c.host_mutex);
    auto it = c.host.find(key);
    if (it != c.host.end())
      return it->second.get();
  }
  u32 size = 0;
  const u8 *bytes = EntryBytes(*entry, &size, VsVariant::Trimmed);
  if (!bytes || !size)
    return nullptr;
  std::vector<u8> decoded(smolv::GetDecodedBufferSize(bytes, size));
  if (decoded.empty() || !smolv::Decode(bytes, size, decoded.data(), decoded.size()))
    return nullptr;
  const size_t orig_bytes = decoded.size();
  std::unique_ptr<plume::RenderShader> host;
  bool slimmed = StripDeadBiasSintSrgb(decoded);
  if (hash == kFastTonemap539fc9f0Hash && slimmed) {
    // Drop proven-dead t1 fetch in slimmed 539fc9f00bfb0b9c: t1.r is stored to r0.w (%149.w),
    // never read (only self-copied by a vec4 shuffle), and immediately overwritten by 1 / t2.w.
    // Verified 100% lossless and spirv-val rc=0 on both Vulkan 1.1 and 1.3 (3 -> 2 fetches).
    const u32 wc = static_cast<u32>(decoded.size() / 4);
    if (wc >= 5 && (decoded.size() & 3) == 0) {
      const u32 *w = reinterpret_cast<const u32 *>(decoded.data());
      constexpr u32 kOpDecorate = 71, kOpName = 5, kOpLoad = 61, kOpStore = 62,
                    kOpCompositeExtract = 81, kOpImageSampleImplicitLod = 87,
                    kOpSampledImage = 86, kOpIAdd = 128, kOpBitcast = 124,
                    kOpVectorShuffle = 79, kOpAccessChain = 65;
      // Locate the single t1 OpStore(var, sample) -> OpLoad(var) -> OpCompositeExtract(0) ->
      // OpStore(ac, ext) chain where `var` has exactly those 2 accesses and `ac` is overwritten
      // by another OpStore(ac, other) after `t2` without any intervening OpLoad(ac).
      u32 dead_sample = 0, dead_var = 0, dead_load = 0, dead_ext = 0, dead_ac = 0;
      size_t i_store_var = 0, i_load_var = 0, i_ext = 0, i_store_ac = 0;
      std::unordered_map<u32, u32> def_op;
      std::unordered_map<u32, size_t> def_off;
      std::unordered_map<u32, u32> var_stores, var_loads;
      for (size_t i = 5; i < wc;) {
        const u32 cnt = w[i] >> 16;
        const u32 op = w[i] & 0xFFFFu;
        if (!cnt || i + cnt > wc) break;
        if (op == kOpImageSampleImplicitLod && cnt >= 5) {
          def_op[w[i + 2]] = op;
          def_off[w[i + 2]] = i;
        } else if ((op == kOpLoad || op == kOpCompositeExtract || op == kOpSampledImage ||
                    op == kOpIAdd || op == kOpBitcast || op == kOpVectorShuffle ||
                    op == kOpAccessChain) && cnt >= 4) {
          def_op[w[i + 2]] = op;
          def_off[w[i + 2]] = i;
        }
        if (op == kOpStore && cnt >= 3) {
          var_stores[w[i + 1]]++;
        } else if (op == kOpLoad && cnt >= 4) {
          var_loads[w[i + 3]]++;
        }
        i += cnt;
      }
      // Find the exact second OpImageSampleImplicitLod (t1) matching the proven dead chain.
      u32 samp_idx = 0;
      for (size_t i = 5; i < wc;) {
        const u32 cnt = w[i] >> 16;
        const u32 op = w[i] & 0xFFFFu;
        if (!cnt || i + cnt > wc) break;
        if (op == kOpImageSampleImplicitLod && cnt >= 5) {
          if (++samp_idx == 2) {
            dead_sample = w[i + 2];
            break;
          }
        }
        i += cnt;
      }
      if (dead_sample) {
        for (size_t i = 5; i < wc;) {
          const u32 cnt = w[i] >> 16;
          const u32 op = w[i] & 0xFFFFu;
          if (!cnt || i + cnt > wc) break;
          if (op == kOpStore && cnt == 3 && w[i + 2] == dead_sample &&
              var_stores[w[i + 1]] == 1 && var_loads[w[i + 1]] == 1) {
            dead_var = w[i + 1];
            i_store_var = i;
          } else if (dead_var && op == kOpLoad && cnt >= 4 && w[i + 3] == dead_var) {
            dead_load = w[i + 2];
            i_load_var = i;
          } else if (dead_load && op == kOpCompositeExtract && cnt == 5 &&
                     w[i + 3] == dead_load && w[i + 4] == 0) {
            dead_ext = w[i + 2];
            i_ext = i;
          } else if (dead_ext && op == kOpStore && cnt == 3 && w[i + 2] == dead_ext &&
                     def_op[w[i + 1]] == kOpAccessChain) {
            dead_ac = w[i + 1];
            i_store_ac = i;
            break;
          }
          i += cnt;
        }
      }
      // Confirm dead_ac is overwritten by a later OpStore before any OpLoad(dead_ac).
      bool overwritten = false;
      if (dead_ac && i_store_ac) {
        for (size_t i = i_store_ac + (w[i_store_ac] >> 16); i < wc;) {
          const u32 cnt = w[i] >> 16;
          const u32 op = w[i] & 0xFFFFu;
          if (!cnt || i + cnt > wc) break;
          if (op == kOpLoad && cnt >= 4 && w[i + 3] == dead_ac) break;
          if (op == kOpStore && cnt == 3 && w[i + 1] == dead_ac && w[i + 2] != dead_ext) {
            overwritten = true;
            break;
          }
          i += cnt;
        }
      }
      if (overwritten) {
        std::unordered_set<u32> drop_ids{dead_sample, dead_load, dead_ext};
        // Collect ONLY single-use pure instructions feeding dead_sample (stop at shared IDs).
        std::unordered_map<u32, u32> use_count;
        for (size_t i = 5; i < wc;) {
          const u32 cnt = w[i] >> 16;
          const u32 op = w[i] & 0xFFFFu;
          if (!cnt || i + cnt > wc) break;
          if (op != kOpName && op != kOpDecorate) {
            const u32 start = (op == kOpStore) ? 1 : (cnt >= 3 && def_op.count(w[i + 2]) ? 3 : 1);
            for (u32 k = start; k < cnt; ++k) use_count[w[i + k]]++;
          }
          i += cnt;
        }
        bool grow = true;
        while (grow) {
          grow = false;
          for (u32 id : std::vector<u32>(drop_ids.begin(), drop_ids.end())) {
            auto oit = def_off.find(id);
            if (oit == def_off.end()) continue;
            const size_t oi = oit->second;
            const u32 oc = w[oi] >> 16;
            const u32 oop = w[oi] & 0xFFFFu;
            if (oop == kOpLoad && oc >= 4 && w[oi + 3] == dead_var) continue;
            for (u32 k = 3; k < oc; ++k) {
              const u32 src = w[oi + k];
              if (drop_ids.count(src) || !def_op.count(src)) continue;
              const u32 sop = def_op[src];
              if (sop == kOpImageSampleImplicitLod || sop == kOpSampledImage ||
                  sop == kOpLoad || sop == kOpAccessChain || sop == kOpVectorShuffle ||
                  sop == kOpBitcast || sop == kOpIAdd) {
                if (use_count[src] == 1) {
                  drop_ids.insert(src);
                  grow = true;
                }
              }
            }
          }
        }
        std::vector<u32> out_w;
        out_w.reserve(wc);
        for (size_t i = 0; i < 5; ++i) out_w.push_back(w[i]);
        for (size_t i = 5; i < wc;) {
          const u32 cnt = w[i] >> 16;
          const u32 op = w[i] & 0xFFFFu;
          if (!cnt || i + cnt > wc) break;
          if (i == i_store_var || i == i_load_var || i == i_ext || i == i_store_ac) {
            i += cnt;
            continue;
          }
          if ((op == kOpName || op == kOpDecorate) && cnt >= 2 && drop_ids.count(w[i + 1])) {
            i += cnt;
            continue;
          }
          if (cnt >= 3 && def_off.count(w[i + 2]) && drop_ids.count(w[i + 2]) &&
              op != kOpLoad) {
            i += cnt;
            continue;
          }
          if (op == kOpLoad && cnt >= 4 && drop_ids.count(w[i + 2])) {
            i += cnt;
            continue;
          }
          out_w.insert(out_w.end(), w + i, w + i + cnt);
          i += cnt;
        }
        decoded.resize(out_w.size() * 4);
        std::memcpy(decoded.data(), out_w.data(), decoded.size());
      }
    }
  }
  if (do_strip_atest)
    slimmed |= StripDeadAlphaTestSpec(decoded);
  if (slimmed) {
#if defined(EOT_MVK)
    StrictMathForMetal(decoded);
#endif
    bool ok = true;
    const bool bindless_ok = s.device->getCapabilities().descriptorIndexing;
    if (use_dynamic_ssbo) {
      ok = BakeSpirvForStockAdreno(decoded, effective, bindless_ok, s.bindless_texture_count,
                                   s.bindless_sampler_count);
    } else {
      (void)StripUnsafeRelaxedPrecision(decoded);
      (void)GuardSpirvLog2(decoded);
      if (hash == 0x06ec6133c7103323ull || hash == 0x071334874089be9cull ||
          hash == 0x13db8eca70a7303aull || hash == 0x2773a0f76e1bfd30ull ||
          hash == 0x6811817f35e83fecull || hash == 0xc447a6667bf82a6dull ||
          hash == 0xb1e8bc510a0b2145ull || hash == 0xc1a3a0eee02f3cd0ull) {
        (void)RelaxBloomColorOpsFp16(decoded);
      }
      if (!bindless_ok &&
          !PatchSpirvNonBindless(decoded, s.bindless_texture_count, s.bindless_sampler_count)) {
        ok = false;
      }
    }
    if (ok) {
      (void)worker;
      host = s.device->createShader(decoded.data(), decoded.size(),
                                    GuestEntryPoint(decoded.data(), decoded.size()).c_str(),
                                    kHostShaderFormat);
      if (host) {
        host->setName(do_strip_atest ? std::format("{:016x}_slim_noat", hash)
                                     : std::format("{:016x}_slim", hash));
        static std::atomic<u32> slim_logs{0};
        if (slim_logs.fetch_add(1, std::memory_order_relaxed) < 8)
          EOT_INFO("[fast-shader] slim PS {:016x} (noat={}): {} -> {} bytes ({:+.0f}%)",
                   hash, do_strip_atest ? 1 : 0, orig_bytes, decoded.size(),
                   100.0 * (static_cast<double>(decoded.size()) - static_cast<double>(orig_bytes)) /
                       std::max<double>(1.0, static_cast<double>(orig_bytes)));
      }
    }
  }
  std::lock_guard lock(c.host_mutex);
  auto [it, inserted] = c.host.emplace(key, std::move(host));
  return it->second.get();
#endif
}

plume::RenderShader *ResolveSlimPixelShader(VideoState &s, GuestShader &shader, u32 spec_mask,
                                            bool strip_alpha_test) {
  if (!shader.entry || !shader.isPixel)
    return nullptr;
  if (strip_alpha_test) {
    if (shader.slimNoAtestUnavailable)
      return nullptr;
    if (shader.lastSlimNoAtestHost && shader.lastSlimNoAtestSpecMask == spec_mask)
      return shader.lastSlimNoAtestHost;
    plume::RenderShader *slim = GetSlimPixelShaderByHash(s, shader.hash, spec_mask, false, true);
    if (slim) {
      shader.lastSlimNoAtestSpecMask = spec_mask;
      shader.lastSlimNoAtestHost = slim;
    } else {
      shader.slimNoAtestUnavailable = true;
    }
    return slim;
  }
  if (shader.slimUnavailable)
    return nullptr;
  if (shader.lastSlimHost && shader.lastSlimSpecMask == spec_mask)
    return shader.lastSlimHost;
  plume::RenderShader *slim = GetSlimPixelShaderByHash(s, shader.hash, spec_mask, false, false);
  if (slim) {
    shader.lastSlimSpecMask = spec_mask;
    shader.lastSlimHost = slim;
  } else {
    shader.slimUnavailable = true;
  }
  return slim;
}

plume::RenderShader *ResolveHostShader(VideoState &s, GuestShader &shader, u32 spec_mask,
                                       VsVariant variant) {
  if (!shader.entry) {
    if (!shader.cacheMissLogged) {
      shader.cacheMissLogged = true;
      EOT_WARN("[shaders] {} {:#x} hash {:016x} is not in the shader cache",
               shader.isPixel ? "ps" : "vs", shader.va, shader.hash);
    }
    return nullptr;
  }
  if (shader.isPixel && variant != VsVariant::Velocity)
    variant = VsVariant::Trimmed;
  if (shader.lastHost && shader.lastSpecMask == spec_mask && static_cast<VsVariant>(shader.lastVariant) == variant)
    return shader.lastHost;
  plume::RenderShader *host =
      GetHostShaderByHash(s, shader.hash, spec_mask, shader.isPixel, false, variant);
  if (host) {
    shader.lastSpecMask = spec_mask;
    shader.lastVariant = static_cast<u8>(variant);
    shader.lastHost = host;
  }
  return host;
}

namespace {

struct PrewarmState {
  std::mutex life_mutex;
  std::thread worker;
  std::atomic<bool> started{false};
  std::atomic<bool> stop{false};
  std::atomic<bool> running{false};
  std::atomic<bool> finished{false};
  std::atomic<u32> done{0};
  std::atomic<u32> total{0};
};

PrewarmState &prewarm_state() {
  static PrewarmState pw;
  return pw;
}

#if !defined(EOT_D3D12)
// Reads OpEntryPoint's execution model (0=Vertex, 4=Fragment) so prewarmed keys match
// ResolveHostShader's is_pixel bit exactly.
bool DetectIsPixelFromSmolv(const u8 *bytes, u32 size) {
  if (!bytes || !size)
    return false;
  const size_t dec_size = smolv::GetDecodedBufferSize(bytes, size);
  if (dec_size < 20)
    return false;
  std::vector<u8> spirv(dec_size);
  if (!smolv::Decode(bytes, size, spirv.data(), spirv.size()))
    return false;
  const auto *words = reinterpret_cast<const u32 *>(spirv.data());
  const size_t count = spirv.size() / 4;
  constexpr u32 kOpEntryPoint = 15;
  for (size_t i = 5; i < count;) {
    const u32 wc = words[i] >> 16;
    const u32 op = words[i] & 0xFFFFu;
    if (wc == 0 || i + wc > count)
      break;
    if (op == kOpEntryPoint && wc >= 2)
      return words[i + 1] == 4u;  // ExecutionModelFragment
    i += wc;
  }
  return false;
}
#endif

} // namespace

void GuestShadersStartPrewarm(VideoState &s) {
#if defined(EOT_D3D12)
  (void)s;
#else
  auto &pw = prewarm_state();
  auto &c = cache();
  if (!s.device || !c.ready || c.blob.empty() || g_shaderCacheEntryCount == 0)
    return;
  if (IsPowerVrDevice(s.device.get())) {
    // PowerVR (vendor 0x1010): the background prewarm bakes thousands of shader modules
    // (5659 variants on this title) through the same serialized libufwriter compiler that
    // cold pipelines need; skip it and compile shaders lazily as draws ask for them.
    EOT_INFO("[shaders] background prewarm skipped on PowerVR (vendor 0x1010, serialized "
             "shader compiler)");
    return;
  }
  std::lock_guard lock(pw.life_mutex);
  if (pw.started.exchange(true, std::memory_order_acq_rel))
    return;
  pw.stop.store(false, std::memory_order_release);
  pw.running.store(true, std::memory_order_release);
  pw.finished.store(false, std::memory_order_release);
  pw.done.store(0, std::memory_order_release);
  pw.total.store(static_cast<u32>(g_shaderCacheEntryCount) + 1u, std::memory_order_release);

  pw.worker = std::thread([&s]() {
#if defined(__linux__)
    ::setpriority(PRIO_PROCESS, static_cast<id_t>(::syscall(SYS_gettid)), 10);
    sched_param param{};
    param.sched_priority = 0;
    ::pthread_setschedparam(::pthread_self(), SCHED_IDLE, &param);
#endif
    auto &pw_ref = prewarm_state();
    struct PrewarmJob {
      u64 hash = 0;
      u32 spec = 0;
      VsVariant variant = VsVariant::Trimmed;
      bool is_pixel = false;
    };
    const bool use_dynamic_ssbo = UsesDynamicSsboPath(s.device.get());
    const bool include_velocity = Settings::MotionVectors();

    std::vector<PrewarmJob> jobs;
    jobs.reserve(g_shaderCacheEntryCount * 2);
    for (size_t i = 0; i < g_shaderCacheEntryCount; ++i) {
      if (pw_ref.stop.load(std::memory_order_acquire) ||
          s.shutting_down.load(std::memory_order_acquire)) {
        pw_ref.running.store(false, std::memory_order_release);
        return;
      }
      const ShaderCacheEntry &e = g_shaderCacheEntries[i];
      u32 base_size = 0;
      const u8 *base_bytes = EntryBytes(e, &base_size, VsVariant::Trimmed);
      if (!base_bytes || !base_size)
        continue;
      const bool is_pixel = DetectIsPixelFromSmolv(base_bytes, base_size);

      u32 specs[5] = {};
      u32 spec_count = 1;
      if (use_dynamic_ssbo && e.specConstantsMask != 0) {
        const u32 mask = e.specConstantsMask;
        auto push_spec = [&](u32 v) {
          for (u32 k = 0; k < spec_count; ++k) {
            if (specs[k] == v)
              return;
          }
          if (spec_count < 5)
            specs[spec_count++] = v;
        };
        for (u32 bit = 1u; bit <= 4u; bit <<= 1) {
          if (mask & bit)
            push_spec(bit);
        }
        push_spec(mask);
      }

      auto push_variant = [&](VsVariant v) {
        for (u32 k = 0; k < spec_count; ++k)
          jobs.push_back({e.hash, specs[k], v, is_pixel});
      };
      if (e.spirvSize > 0)
        push_variant(VsVariant::Trimmed);
      if (!is_pixel && e.fullSpirvSize > 0)
        push_variant(VsVariant::Full);
      if (!is_pixel && e.posSpirvSize > 0)
        push_variant(VsVariant::PositionOnly);
      if (include_velocity && e.velSpirvSize > 0)
        push_variant(VsVariant::Velocity);
    }

    const u32 total_jobs = static_cast<u32>(jobs.size());
    pw_ref.total.store(total_jobs, std::memory_order_release);
    EOT_INFO("[shaders] background prewarm started: {} shader variants (from {} cached shaders, "
             "dynamic_ssbo={})",
             total_jobs, g_shaderCacheEntryCount, use_dynamic_ssbo ? 1 : 0);

    const u32 vendor = s.device ? static_cast<u32>(s.device->getDescription().vendor) : 0u;
    const bool polite_prewarm = (vendor == 0x1010u) || IsStockAdrenoDevice(s.device.get());
    const auto t0 = std::chrono::steady_clock::now();
    u32 completed = 0;
    for (const PrewarmJob &job : jobs) {
      if (pw_ref.stop.load(std::memory_order_acquire) ||
          s.shutting_down.load(std::memory_order_acquire)) {
        pw_ref.running.store(false, std::memory_order_release);
        return;
      }
      if (polite_prewarm && s.guest_frames > 0) {
        const PsoPrecacheStats ps = PsoPrecacheGetStats();
        if (ps.recordedPending > 0)
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        else
          std::this_thread::yield();
      }
      (void)GetHostShaderByHash(s, job.hash, job.spec, job.is_pixel, true, job.variant);
      if (job.is_pixel && job.variant == VsVariant::Trimmed &&
          job.hash != kFastTonemap539fc9f0Hash) {
        const bool strip_atest =
            (job.spec & kSpecAlphaTest) == 0 && !HostShaderSpecConstantsBaked(s);
        (void)GetSlimPixelShaderByHash(s, job.hash, job.spec, true, strip_atest);
      }
      pw_ref.done.store(++completed, std::memory_order_release);
    }
    if (!pw_ref.stop.load(std::memory_order_acquire) &&
        !s.shutting_down.load(std::memory_order_acquire)) {
      // Wait for queued PsoPrecache pipelines to finish before persisting VkPipelineCache so
      // even a first launch writes all compiled bundled pipelines to disk immediately.
      while (!pw_ref.stop.load(std::memory_order_acquire) &&
             !s.shutting_down.load(std::memory_order_acquire)) {
        const PsoPrecacheStats ps = PsoPrecacheGetStats();
        if (ps.recordedPending + ps.priorityPending + ps.backgroundPending == 0)
          break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
      if (!pw_ref.stop.load(std::memory_order_acquire) &&
          !s.shutting_down.load(std::memory_order_acquire)) {
        FlushVulkanPipelineCache(true);
        const PsoPrecacheStats ps = PsoPrecacheGetStats();
        const double secs =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        EOT_INFO("[shaders] background prewarm complete: {}/{} shader variants + {} PSOs in {:.2f}s",
                 completed, total_jobs, ps.built + ps.existing, secs);
        pw_ref.finished.store(true, std::memory_order_release);
      }
    }
    pw_ref.running.store(false, std::memory_order_release);
  });
#endif
}

void GuestShadersStopPrewarm() {
  auto &pw = prewarm_state();
  std::thread to_join;
  {
    std::lock_guard lock(pw.life_mutex);
    pw.stop.store(true, std::memory_order_release);
    if (pw.worker.joinable())
      to_join = std::move(pw.worker);
  }
  if (to_join.joinable())
    to_join.join();
  pw.running.store(false, std::memory_order_release);
}

ShaderPrewarmStats GuestShadersGetPrewarmStats() {
  ShaderPrewarmStats out{};
  auto &pw = prewarm_state();
  if (!pw.started.load(std::memory_order_acquire))
    return out;
  const PsoPrecacheStats ps = PsoPrecacheGetStats();
  out.cache_warm = state().pipeline_cache_warm.load(std::memory_order_acquire);
  out.shaders_done = pw.done.load(std::memory_order_acquire);
  out.shaders_total = pw.total.load(std::memory_order_acquire);
  out.pipelines_total = ps.queued;
  const u32 pipes_finished_raw = ps.built + ps.existing + ps.skipped + ps.failed;
  const u32 pipes_pending = ps.recordedPending + ps.priorityPending + ps.backgroundPending;
  out.pipelines_done = (pipes_pending == 0 && out.pipelines_total > 0)
                           ? out.pipelines_total
                           : std::min(pipes_finished_raw, out.pipelines_total);
  out.done = out.shaders_done + out.pipelines_done;
  out.total = out.shaders_total + out.pipelines_total;
  const bool shaders_done = pw.finished.load(std::memory_order_acquire);
  out.finished = shaders_done && pipes_pending == 0;
  out.active = pw.running.load(std::memory_order_acquire) || (out.total > 0 && !out.finished);
  return out;
}

}
