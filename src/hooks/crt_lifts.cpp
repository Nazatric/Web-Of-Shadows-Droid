// Strong native ARM64 replacements for hot verified CRT & ECS routines from REA/10.
//
// Every function below was disassembled directly from game/default.xex (flat VA offset
// va - 0x82000000) and matched instruction-for-instruction:
//   - sub_82B25FE0 (305 callers):    memset(dst, val, count) -> returns dst
//   - sub_82B25C18 (51 callers):     strncpy(dst, src, count) -> returns dst
//   - sub_822C7510 (1,614 callers):  StringHash(cstr): signed ASCII lowercase, h = h*33 + c
//   - sub_829C4D78:                  StringHashIntern(out, cstr): *out = cstr && *cstr ? hash : 0
//   - sub_829C4E28 (15,121 callers): StringHash::ctor(out, skip, cstr, prehashed)
//   - sub_822C65F0 (3,187 callers):  ECS::GetComponent(container, comp_id): native atomic + CNT
//   - sub_822C66C0 (1,266 callers):  ECS::GetComponentFast(entity, comp_id): leaf CNT + mod 63
//
// Built as part of the wos_common OBJECT library so strong symbols override ReXGlue's weak ones.

#include <cstdint>
#include <cstring>
#include <thread>

#include <rex/ppc/context.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/types.h>

namespace wos::hooks::crt_lifts {

constexpr rex::u32 kGuestMin = 0x00010000u;
constexpr rex::u32 kGuestMax = 0xF0000000u;

inline bool ValidGuest(rex::u32 addr) noexcept {
  return addr >= kGuestMin && addr < kGuestMax;
}

inline bool ValidGuestRange(rex::u32 addr, rex::u32 len) noexcept {
  return ValidGuest(addr) && len <= (kGuestMax - addr);
}

inline rex::u32 LoadBE32(const rex::u8* base, rex::u32 addr) noexcept {
  rex::u32 v = 0;
  std::memcpy(&v, base + addr, 4);
  return __builtin_bswap32(v);
}

inline void StoreBE32(rex::u8* base, rex::u32 addr, rex::u32 val) noexcept {
  const rex::u32 be = __builtin_bswap32(val);
  std::memcpy(base + addr, &be, 4);
}

// Matches 0x822C7510..0x822C755C exactly (including signed char sign-extension for bytes >= 0x80).
inline rex::u32 HashString(const char* p) noexcept {
  rex::u32 h = 0;
  while (true) {
    const auto raw = static_cast<unsigned char>(*p++);
    if (raw == 0) {
      return h;
    }
    auto c = static_cast<int8_t>(raw);
    if (c >= 0x41 && c <= 0x5A) {
      c = static_cast<int8_t>(c + 0x20);
    }
    h = (h << 5) + h + static_cast<rex::u32>(static_cast<int32_t>(c));
  }
}

// Matches PowerPC `slw r_dst, 1, r_shift`: shifts by (r_shift & 0x3F), yielding 0 when >= 32.
inline rex::u32 PpcSlw1(rex::u32 shift) noexcept {
  const rex::u32 s = shift & 0x3Fu;
  return (s < 32u) ? (1u << s) : 0u;
}

// Matches 0x822C6610..0x822C669C SWAR popcount + magic mulhwu mod 63.
inline rex::u32 PopcountMod63(rex::u32 x) noexcept {
  return static_cast<rex::u32>(__builtin_popcount(x)) % 63u;
}

// Matches 0x822C0DB0 + 0x829C5150 recursive spinlock at (container + 0x18).
inline void AcquireEcsLock(PPCContext& ctx, rex::u8* base, rex::u32 lock_va) noexcept {
  const rex::u32 kpcr = ctx.r13.u32;
  if (!ValidGuest(kpcr)) {
    return;
  }
  const rex::u32 ethread = LoadBE32(base, kpcr + 0x100u);
  if (!ValidGuest(ethread)) {
    return;
  }
  const rex::u32 tid = LoadBE32(base, ethread + 0x14Cu);
  const rex::u64 owner_be = __builtin_bswap64(static_cast<rex::u64>(tid));
  auto* owner_ptr = reinterpret_cast<rex::u64*>(base + lock_va);
  if (__atomic_load_n(owner_ptr, __ATOMIC_RELAXED) == owner_be) {
    StoreBE32(base, lock_va + 8u, LoadBE32(base, lock_va + 8u) + 1u);
    return;
  }
  rex::u32 spins = 0;
  for (;;) {
    rex::u64 expected = 0;
    if (__atomic_compare_exchange_n(owner_ptr, &expected, owner_be, false, __ATOMIC_ACQUIRE,
                                    __ATOMIC_RELAXED)) {
      StoreBE32(base, lock_va + 8u, 1u);
      return;
    }
    if (++spins < 8u) {
#if defined(__aarch64__)
      asm volatile("yield" ::: "memory");
#endif
    } else {
      std::this_thread::yield();
    }
  }
}

inline void ReleaseEcsLock(rex::u8* base, rex::u32 lock_va) noexcept {
  const rex::u32 next_count = LoadBE32(base, lock_va + 8u) - 1u;
  StoreBE32(base, lock_va + 8u, next_count);
  if (next_count == 0u) {
    auto* owner_ptr = reinterpret_cast<rex::u64*>(base + lock_va);
    __atomic_store_n(owner_ptr, 0ull, __ATOMIC_RELEASE);
  }
}

}  // namespace wos::hooks::crt_lifts

extern "C" void sub_82B25FE0(PPCContext& ctx, rex::u8* base) {
  using namespace wos::hooks::crt_lifts;
  const rex::u32 dst = ctx.r3.u32;
  const int val = static_cast<unsigned char>(ctx.r4.u32);
  const rex::u32 count = ctx.r5.u32;
  if (count != 0u && ValidGuestRange(dst, count)) {
    std::memset(base + dst, val, count);
  }
  ctx.r3.u64 = dst;
}

extern "C" void sub_82B25C18(PPCContext& ctx, rex::u8* base) {
  using namespace wos::hooks::crt_lifts;
  const rex::u32 dst = ctx.r3.u32;
  const rex::u32 src = ctx.r4.u32;
  const rex::u32 count = ctx.r5.u32;
  if (count != 0u && ValidGuestRange(dst, count) && ValidGuest(src)) {
    std::strncpy(reinterpret_cast<char*>(base + dst),
                 reinterpret_cast<const char*>(base + src), count);
  }
  ctx.r3.u64 = dst;
}

extern "C" void sub_822C7510(PPCContext& ctx, rex::u8* base) {
  using namespace wos::hooks::crt_lifts;
  const rex::u32 str = ctx.r3.u32;
  if (!ValidGuest(str)) {
    ctx.r3.u64 = 0;
    return;
  }
  ctx.r3.u64 = HashString(reinterpret_cast<const char*>(base + str));
}

extern "C" void sub_829C4D78(PPCContext& ctx, rex::u8* base) {
  using namespace wos::hooks::crt_lifts;
  const rex::u32 out = ctx.r3.u32;
  const rex::u32 str = ctx.r4.u32;
  if (!ValidGuestRange(out, 4u)) {
    return;
  }
  if (str == 0u || !ValidGuest(str)) {
    StoreBE32(base, out, 0u);
    return;
  }
  const auto* p = reinterpret_cast<const char*>(base + str);
  StoreBE32(base, out, (p[0] == '\0') ? 0u : HashString(p));
}

extern "C" void sub_829C4E28(PPCContext& ctx, rex::u8* base) {
  using namespace wos::hooks::crt_lifts;
  if (ctx.r4.u32 != 0u) {
    return;
  }
  const rex::u32 out = ctx.r3.u32;
  if (!ValidGuestRange(out, 4u)) {
    return;
  }
  const rex::u32 prehashed = ctx.r6.u32;
  if (prehashed != 0u) {
    StoreBE32(base, out, prehashed);
    return;
  }
  const rex::u32 str = ctx.r5.u32;
  if (str != 0u && ValidGuest(str)) {
    const auto* p = reinterpret_cast<const char*>(base + str);
    StoreBE32(base, out, (p[0] == '\0') ? 0u : HashString(p));
    return;
  }
  StoreBE32(base, out, 0u);
}

extern "C" void sub_822C65F0(PPCContext& ctx, rex::u8* base) {
  using namespace wos::hooks::crt_lifts;
  const rex::u32 container = ctx.r3.u32;
  const rex::u32 comp_id = ctx.r4.u32;
  if (!ValidGuestRange(container, 0x2Cu)) {
    ctx.r3.u64 = 0;
    return;
  }
  const rex::u32 lock_va = container + 0x18u;
  AcquireEcsLock(ctx, base, lock_va);
  const rex::u32 mask = LoadBE32(base, container + 0x28u);
  const rex::u32 table = LoadBE32(base, container + 0x08u);
  const rex::u32 bit = PpcSlw1(comp_id);
  const rex::u32 idx = PopcountMod63(mask & (bit - 1u));
  rex::u32 result = 0u;
  if (ValidGuestRange(table, (idx + 1u) * 4u)) {
    result = LoadBE32(base, table + idx * 4u);
  }
  ReleaseEcsLock(base, lock_va);
  ctx.r3.u64 = result;
}

extern "C" void sub_822C66C0(PPCContext& ctx, rex::u8* base) {
  using namespace wos::hooks::crt_lifts;
  const rex::u32 entity = ctx.r3.u32;
  const int32_t comp_id = static_cast<int32_t>(ctx.r4.u32);
  if (!ValidGuestRange(entity, 0x690u)) {
    ctx.r3.u64 = 0;
    return;
  }
  const rex::u32 container = LoadBE32(base, entity + 0x684u);
  if (container == 0u || !ValidGuestRange(container, 0x0Cu)) {
    ctx.r3.u64 = 0;
    return;
  }
  const rex::u32 mask_lo = LoadBE32(base, entity + 0x688u);
  rex::u32 idx = 0u;
  if (comp_id < 0x20) {
    const rex::u32 bit = PpcSlw1(static_cast<rex::u32>(comp_id));
    if ((mask_lo & bit) == 0u) {
      ctx.r3.u64 = 0;
      return;
    }
    idx = PopcountMod63(mask_lo & (bit - 1u));
  } else {
    const rex::u32 mask_hi = LoadBE32(base, entity + 0x68Cu);
    const rex::u32 bit = PpcSlw1(static_cast<rex::u32>(comp_id - 0x20));
    if ((mask_hi & bit) == 0u) {
      ctx.r3.u64 = 0;
      return;
    }
    idx = PopcountMod63(mask_lo) + PopcountMod63(mask_hi & (bit - 1u));
  }
  const rex::u32 table = LoadBE32(base, container + 0x08u);
  ctx.r3.u64 = ValidGuestRange(table, (idx + 1u) * 4u) ? LoadBE32(base, table + idx * 4u) : 0u;
}

// Verified from game/default.xex (806 static call sites): memcpy(dst, src, count) -> returns dst.
// Uses std::memmove for overlap safety at identical ARM64 speed on non-overlapping regions.
extern "C" void sub_82B24BC0(PPCContext& ctx, rex::u8* base) {
  using namespace wos::hooks::crt_lifts;
  const rex::u32 dst = ctx.r3.u32;
  const rex::u32 src = ctx.r4.u32;
  const rex::u32 count = ctx.r5.u32;
  if (count != 0u && dst != src && ValidGuestRange(dst, count) && ValidGuestRange(src, count)) {
    std::memmove(base + dst, base + src, count);
  }
  ctx.r3.u64 = dst;
}

// Verified from game/default.xex (27 static call sites): memmove(dst, src, count) -> returns dst.
extern "C" void sub_82B26080(PPCContext& ctx, rex::u8* base) {
  using namespace wos::hooks::crt_lifts;
  const rex::u32 dst = ctx.r3.u32;
  const rex::u32 src = ctx.r4.u32;
  const rex::u32 count = ctx.r5.u32;
  if (count != 0u && dst != src && ValidGuestRange(dst, count) && ValidGuestRange(src, count)) {
    std::memmove(base + dst, base + src, count);
  }
  ctx.r3.u64 = dst;
}

// Verified from game/default.xex (1,358 static call sites): recursive ECS spinlock acquire.
extern "C" void sub_822C0DB0(PPCContext& ctx, rex::u8* base) {
  using namespace wos::hooks::crt_lifts;
  const rex::u32 lock_va = ctx.r3.u32;
  if (ValidGuestRange(lock_va, 12u)) {
    AcquireEcsLock(ctx, base, lock_va);
  }
}
