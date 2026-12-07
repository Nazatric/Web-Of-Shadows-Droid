#include "hooks/ppc_interpreter.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

namespace wos::hooks::ppc_interp {

namespace {

constexpr uint32_t kReturnSentinel = 0xFFFFFFFCu;

int32_t SignExt16(uint32_t imm) noexcept {
  return static_cast<int32_t>(static_cast<int16_t>(imm & 0xFFFFu));
}

int32_t SignExt26(uint32_t imm) noexcept {
  const uint32_t shifted = (imm & 0x03FFFFFCu) << 6;
  return static_cast<int32_t>(shifted) >> 6;
}

uint32_t Rotl32(uint32_t v, uint32_t sh) noexcept {
  sh &= 31u;
  return sh == 0 ? v : ((v << sh) | (v >> (32u - sh)));
}

uint64_t Rotl64(uint64_t v, uint32_t sh) noexcept {
  sh &= 63u;
  return sh == 0 ? v : ((v << sh) | (v >> (64u - sh)));
}

uint32_t Mask32(uint32_t mb, uint32_t me) noexcept {
  const uint32_t m_start = 0xFFFFFFFFu >> (mb & 31u);
  const uint32_t m_end = ((me & 31u) == 31u) ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> ((me & 31u) + 1u));
  return (mb <= me) ? (m_start & m_end) : (m_start | m_end);
}

uint64_t Mask64FromB(uint32_t mb) noexcept {
  mb &= 63u;
  return 0xFFFFFFFFFFFFFFFFull >> mb;
}

uint64_t Mask64ToE(uint32_t me) noexcept {
  me &= 63u;
  return me == 63u ? 0xFFFFFFFFFFFFFFFFull : ~(0xFFFFFFFFFFFFFFFFull >> (me + 1u));
}

void UpdateCr0(GuestState& s, int64_t value) noexcept {
  s.cr[0].lt = value < 0 ? 1 : 0;
  s.cr[0].gt = value > 0 ? 1 : 0;
  s.cr[0].eq = value == 0 ? 1 : 0;
  s.cr[0].so = s.xer.so;
}

bool TestBranchCondition(GuestState& s, uint32_t bo, uint32_t bi) noexcept {
  const bool no_ctr = ((bo >> 2) & 1u) != 0;
  const bool ctr_ok = no_ctr || ([&]() {
    --s.ctr;
    const bool expect_zero = ((bo >> 1) & 1u) != 0;
    const uint32_t ctr32 = static_cast<uint32_t>(s.ctr);
    return expect_zero ? (ctr32 == 0) : (ctr32 != 0);
  }());

  const bool ignore_cr = ((bo >> 4) & 1u) != 0;
  const bool expect_set = ((bo >> 3) & 1u) != 0;
  const bool cr_bit = s.cr[(bi >> 2) & 7u].TestBit(bi & 3u);
  const bool cr_ok = ignore_cr || (cr_bit == expect_set);
  return ctr_ok && cr_ok;
}

uint32_t EffectiveAddressZeroOrReg(const GuestState& s, uint32_t ra, int32_t disp) noexcept {
  const uint64_t base = (ra == 0) ? 0ull : s.gpr[ra];
  return static_cast<uint32_t>(base + static_cast<int64_t>(disp));
}

uint32_t EffectiveAddressIndexed(const GuestState& s, uint32_t ra, uint32_t rb) noexcept {
  const uint64_t base = (ra == 0) ? 0ull : s.gpr[ra];
  return static_cast<uint32_t>(base + s.gpr[rb]);
}

bool TryReadFloat32AsDouble(const GuestMemoryInterface& memory, uint32_t addr, double& out) noexcept {
  const auto bits = memory.ReadU32(addr);
  if (!bits) {
    return false;
  }
  float f = 0.0f;
  std::memcpy(&f, &*bits, sizeof(f));
  out = static_cast<double>(f);
  return true;
}

bool TryReadDouble(const GuestMemoryInterface& memory, uint32_t addr, double& out) noexcept {
  const auto bits = memory.ReadU64(addr);
  if (!bits) {
    return false;
  }
  std::memcpy(&out, &*bits, sizeof(out));
  return true;
}

bool TryWriteDoubleAsFloat32(const GuestMemoryInterface& memory, uint32_t addr, double v) noexcept {
  const float f = static_cast<float>(v);
  uint32_t bits = 0;
  std::memcpy(&bits, &f, sizeof(bits));
  return memory.WriteU32(addr, bits);
}

bool TryWriteDouble(const GuestMemoryInterface& memory, uint32_t addr, double v) noexcept {
  uint64_t bits = 0;
  std::memcpy(&bits, &v, sizeof(bits));
  return memory.WriteU64(addr, bits);
}

uint16_t Swap16(uint16_t v) noexcept { return static_cast<uint16_t>((v >> 8) | (v << 8)); }

uint32_t Swap32(uint32_t v) noexcept {
  return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) | ((v & 0x00FF0000u) >> 8) |
         ((v & 0xFF000000u) >> 24);
}

void UpdateFloatCompare(GuestState& state, uint32_t crf, double a, double b) noexcept {
  if (std::isnan(a) || std::isnan(b)) {
    state.cr[crf] = {0, 0, 0, 1};
  } else if (a < b) {
    state.cr[crf] = {1, 0, 0, 0};
  } else if (a > b) {
    state.cr[crf] = {0, 1, 0, 0};
  } else {
    state.cr[crf] = {0, 0, 1, 0};
  }
}

uint64_t FloatToInt64BitsWord(double v, bool round_toward_zero) noexcept {
  int32_t iw = 0;
  if (std::isnan(v) || v <= static_cast<double>(std::numeric_limits<int32_t>::min())) {
    iw = std::numeric_limits<int32_t>::min();
  } else if (v >= static_cast<double>(std::numeric_limits<int32_t>::max())) {
    iw = std::numeric_limits<int32_t>::max();
  } else {
    const double r = round_toward_zero ? std::trunc(v) : std::nearbyint(v);
    iw = static_cast<int32_t>(r);
  }
  return 0xFFF8000000000000ull | static_cast<uint32_t>(iw);
}

}  // namespace

InterpretResult InterpretFunction(GuestState& state, const GuestMemoryInterface& memory,
                                  uint32_t entry_pc, uint32_t max_steps,
                                  uint32_t max_call_depth) {
  InterpretResult res;
  const uint64_t outer_lr = state.lr;
  state.lr = kReturnSentinel;
  state.pc = entry_pc;

  uint32_t call_depth = 0;
  bool have_reservation = false;
  uint32_t reservation_addr = 0;

  while (res.steps < max_steps) {
    if (state.pc == kReturnSentinel) {
      state.lr = outer_lr;
      res.status = InterpretStatus::kReturned;
      res.pc = entry_pc;
      return res;
    }

    const auto fetched = memory.ReadU32(state.pc);
    if (!fetched) {
      state.lr = outer_lr;
      res.status = InterpretStatus::kUnmappedFetch;
      res.pc = state.pc;
      return res;
    }

    const uint32_t insn = *fetched;
    const uint32_t pc = state.pc;
    uint32_t next_pc = pc + 4u;
    ++res.steps;

    const uint32_t op = (insn >> 26) & 0x3Fu;
    const uint32_t rd = (insn >> 21) & 0x1Fu;
    const uint32_t ra = (insn >> 16) & 0x1Fu;
    const uint32_t rb = (insn >> 11) & 0x1Fu;
    const uint32_t rc = insn & 1u;

    auto unmapped = [&]() {
      state.lr = outer_lr;
      res.status = InterpretStatus::kUnmappedAccess;
      res.pc = pc;
      res.opcode = insn;
      return res;
    };
    auto unsupported = [&]() {
      state.lr = outer_lr;
      res.status = InterpretStatus::kUnsupportedInstruction;
      res.pc = pc;
      res.opcode = insn;
      return res;
    };

    switch (op) {
      case 7: {  // mulli
        const int64_t prod = static_cast<int64_t>(state.gpr[ra]) * SignExt16(insn);
        state.gpr[rd] = static_cast<uint64_t>(prod);
        break;
      }
      case 8: {  // subfic
        const uint64_t a = state.gpr[ra];
        const uint64_t imm = static_cast<uint64_t>(static_cast<int64_t>(SignExt16(insn)));
        const uint64_t sum = ~a + imm + 1ull;
        state.xer.ca = (~a > UINT64_MAX - imm) || (a <= imm) ? 1 : 0;
        state.gpr[rd] = sum;
        break;
      }
      case 10: {  // cmpli
        const uint32_t crf = (rd >> 2) & 7u;
        const bool is_64 = (rd & 1u) != 0;
        const uint32_t imm = insn & 0xFFFFu;
        if (is_64) {
          const uint64_t a = state.gpr[ra];
          const uint64_t b = imm;
          state.cr[crf] = {a < b ? uint8_t{1} : uint8_t{0}, a > b ? uint8_t{1} : uint8_t{0},
                           a == b ? uint8_t{1} : uint8_t{0}, state.xer.so};
        } else {
          const uint32_t a = static_cast<uint32_t>(state.gpr[ra]);
          state.cr[crf] = {a < imm ? uint8_t{1} : uint8_t{0}, a > imm ? uint8_t{1} : uint8_t{0},
                           a == imm ? uint8_t{1} : uint8_t{0}, state.xer.so};
        }
        break;
      }
      case 11: {  // cmpi
        const uint32_t crf = (rd >> 2) & 7u;
        const bool is_64 = (rd & 1u) != 0;
        const int32_t imm = SignExt16(insn);
        if (is_64) {
          const int64_t a = static_cast<int64_t>(state.gpr[ra]);
          const int64_t b = imm;
          state.cr[crf] = {a < b ? uint8_t{1} : uint8_t{0}, a > b ? uint8_t{1} : uint8_t{0},
                           a == b ? uint8_t{1} : uint8_t{0}, state.xer.so};
        } else {
          const int32_t a = static_cast<int32_t>(state.gpr[ra]);
          state.cr[crf] = {a < imm ? uint8_t{1} : uint8_t{0}, a > imm ? uint8_t{1} : uint8_t{0},
                           a == imm ? uint8_t{1} : uint8_t{0}, state.xer.so};
        }
        break;
      }
      case 12:    // addic
      case 13: {  // addic.
        const uint64_t a = state.gpr[ra];
        const uint64_t b = static_cast<uint64_t>(static_cast<int64_t>(SignExt16(insn)));
        const uint64_t out = a + b;
        state.xer.ca = (out < a) ? 1 : 0;
        state.gpr[rd] = out;
        if (op == 13) {
          UpdateCr0(state, static_cast<int64_t>(out));
        }
        break;
      }
      case 14: {  // addi / li
        const int64_t disp = SignExt16(insn);
        state.gpr[rd] = (ra == 0) ? static_cast<uint64_t>(disp)
                                  : (state.gpr[ra] + static_cast<uint64_t>(disp));
        break;
      }
      case 15: {  // addis / lis
        const int64_t disp = static_cast<int64_t>(SignExt16(insn)) << 16;
        state.gpr[rd] = (ra == 0) ? static_cast<uint64_t>(disp)
                                  : (state.gpr[ra] + static_cast<uint64_t>(disp));
        break;
      }
      case 16: {  // bc / bca / bcl / bcla
        const uint32_t aa = (insn >> 1) & 1u;
        const uint32_t lk = insn & 1u;
        const int32_t disp = static_cast<int32_t>(static_cast<int16_t>(insn & 0xFFFCu));
        if (TestBranchCondition(state, rd, ra)) {
          if (lk) {
            state.lr = pc + 4u;
          }
          next_pc = aa ? static_cast<uint32_t>(disp)
                       : static_cast<uint32_t>(static_cast<int32_t>(pc) + disp);
        }
        break;
      }
      case 18: {  // b / ba / bl / bla
        const uint32_t aa = (insn >> 1) & 1u;
        const uint32_t lk = insn & 1u;
        const int32_t disp = SignExt26(insn);
        const uint32_t target = aa ? static_cast<uint32_t>(disp)
                                   : static_cast<uint32_t>(static_cast<int32_t>(pc) + disp);
        if (lk) {
          const uint64_t saved_lr = state.lr;
          if (memory.CallCompiled(target, state)) {
            state.lr = saved_lr;
            break;
          }
          if (call_depth >= max_call_depth) {
            state.lr = outer_lr;
            res.status = InterpretStatus::kCallDepthExceeded;
            res.pc = pc;
            res.opcode = insn;
            return res;
          }
          // Inline interpret nested call using a nested GuestState frame preserving outer LR.
          GuestState sub = state;
          ++call_depth;
          const InterpretResult sub_res =
              InterpretFunction(sub, memory, target, max_steps - res.steps, max_call_depth - call_depth);
          --call_depth;
          res.steps += sub_res.steps;
          if (sub_res.status != InterpretStatus::kReturned) {
            state = sub;
            state.lr = outer_lr;
            return sub_res;
          }
          state = sub;
          state.lr = saved_lr;
          state.pc = next_pc;
        } else {
          // Tail jump to another compiled function if available.
          if (memory.CallCompiled(target, state)) {
            state.lr = outer_lr;
            res.status = InterpretStatus::kReturned;
            res.pc = target;
            return res;
          }
          next_pc = target;
        }
        break;
      }
      case 19: {
        const uint32_t xo = (insn >> 1) & 0x3FFu;
        const uint32_t lk = insn & 1u;
        switch (xo) {
          case 16: {  // bclr / blr
            if (TestBranchCondition(state, rd, ra)) {
              const uint32_t target = static_cast<uint32_t>(state.lr);
              if (lk) {
                state.lr = pc + 4u;
              }
              next_pc = target;
            }
            break;
          }
          case 528: {  // bcctr / bctr / bctrl
            if (TestBranchCondition(state, rd | 4u, ra)) {
              const uint32_t target = static_cast<uint32_t>(state.ctr);
              if (lk) {
                const uint64_t saved_lr = state.lr;
                if (memory.CallCompiled(target, state)) {
                  state.lr = saved_lr;
                  break;
                }
                if (call_depth >= max_call_depth) {
                  state.lr = outer_lr;
                  res.status = InterpretStatus::kCallDepthExceeded;
                  res.pc = pc;
                  res.opcode = insn;
                  return res;
                }
                GuestState sub = state;
                ++call_depth;
                const InterpretResult sub_res = InterpretFunction(
                    sub, memory, target, max_steps - res.steps, max_call_depth - call_depth);
                --call_depth;
                res.steps += sub_res.steps;
                if (sub_res.status != InterpretStatus::kReturned) {
                  state = sub;
                  state.lr = outer_lr;
                  return sub_res;
                }
                state = sub;
                state.lr = saved_lr;
                state.pc = next_pc;
              } else {
                if (memory.CallCompiled(target, state)) {
                  state.lr = outer_lr;
                  res.status = InterpretStatus::kReturned;
                  res.pc = target;
                  return res;
                }
                next_pc = target;
              }
            }
            break;
          }
          case 0:    // mcrf
          case 33:   // crnor
          case 129:  // crandc
          case 193:  // crxor
          case 225:  // crnand
          case 257:  // crand
          case 289:  // creqv
          case 417:  // crorc
          case 449: {  // cror
            if (xo == 0) {
              state.cr[(rd >> 2) & 7u] = state.cr[(ra >> 2) & 7u];
            } else {
              const bool a = state.cr[(ra >> 2) & 7u].TestBit(ra & 3u);
              const bool b = state.cr[(rb >> 2) & 7u].TestBit(rb & 3u);
              bool out = false;
              switch (xo) {
                case 33: out = !(a || b); break;
                case 129: out = a && !b; break;
                case 193: out = a != b; break;
                case 225: out = !(a && b); break;
                case 257: out = a && b; break;
                case 289: out = (a == b); break;
                case 417: out = a || !b; break;
                case 449: out = a || b; break;
              }
              auto& dst = state.cr[(rd >> 2) & 7u];
              const uint8_t v = out ? 1 : 0;
              switch (rd & 3u) {
                case 0: dst.lt = v; break;
                case 1: dst.gt = v; break;
                case 2: dst.eq = v; break;
                default: dst.so = v; break;
              }
            }
            break;
          }
          default:
            return unsupported();
        }
        break;
      }
      case 20: {  // rlwimi
        const uint32_t sh = rb;
        const uint32_t mb = (insn >> 6) & 0x1Fu;
        const uint32_t me = (insn >> 1) & 0x1Fu;
        const uint32_t mask = Mask32(mb, me);
        const uint32_t rot = Rotl32(static_cast<uint32_t>(state.gpr[rd]), sh);
        const uint32_t prev = static_cast<uint32_t>(state.gpr[ra]);
        const uint64_t val = static_cast<uint64_t>((rot & mask) | (prev & ~mask));
        state.gpr[ra] = val;
        if (rc) {
          UpdateCr0(state, static_cast<int64_t>(val));
        }
        break;
      }
      case 21: {  // rlwinm
        const uint32_t sh = rb;
        const uint32_t mb = (insn >> 6) & 0x1Fu;
        const uint32_t me = (insn >> 1) & 0x1Fu;
        const uint32_t mask = Mask32(mb, me);
        const uint32_t rot = Rotl32(static_cast<uint32_t>(state.gpr[rd]), sh);
        const uint64_t val = static_cast<uint64_t>(rot & mask);
        state.gpr[ra] = val;
        if (rc) {
          UpdateCr0(state, static_cast<int64_t>(val));
        }
        break;
      }
      case 23: {  // rlwnm
        const uint32_t sh = static_cast<uint32_t>(state.gpr[rb]) & 31u;
        const uint32_t mb = (insn >> 6) & 0x1Fu;
        const uint32_t me = (insn >> 1) & 0x1Fu;
        const uint32_t mask = Mask32(mb, me);
        const uint64_t val = static_cast<uint64_t>(Rotl32(static_cast<uint32_t>(state.gpr[rd]), sh) & mask);
        state.gpr[ra] = val;
        if (rc) {
          UpdateCr0(state, static_cast<int64_t>(val));
        }
        break;
      }
      case 24: {  // ori
        state.gpr[ra] = state.gpr[rd] | (insn & 0xFFFFu);
        break;
      }
      case 25: {  // oris
        state.gpr[ra] = state.gpr[rd] | (static_cast<uint64_t>(insn & 0xFFFFu) << 16);
        break;
      }
      case 26: {  // xori
        state.gpr[ra] = state.gpr[rd] ^ (insn & 0xFFFFu);
        break;
      }
      case 27: {  // xoris
        state.gpr[ra] = state.gpr[rd] ^ (static_cast<uint64_t>(insn & 0xFFFFu) << 16);
        break;
      }
      case 28: {  // andi.
        const uint64_t val = state.gpr[rd] & (insn & 0xFFFFu);
        state.gpr[ra] = val;
        UpdateCr0(state, static_cast<int64_t>(val));
        break;
      }
      case 29: {  // andis.
        const uint64_t val = state.gpr[rd] & (static_cast<uint64_t>(insn & 0xFFFFu) << 16);
        state.gpr[ra] = val;
        UpdateCr0(state, static_cast<int64_t>(val));
        break;
      }
      case 30: {  // rldicl / rldicr / rldic / rldimi (64-bit rotates)
        const uint32_t sh = ((insn >> 11) & 0x1Fu) | (((insn >> 1) & 1u) << 5);
        const uint32_t m_field = ((insn >> 6) & 0x1Fu) | (((insn >> 5) & 1u) << 5);
        const uint32_t xo_md = (insn >> 2) & 0x7u;
        const uint64_t rot = Rotl64(state.gpr[rd], sh);
        if (xo_md == 0) {  // rldicl
          state.gpr[ra] = rot & Mask64FromB(m_field);
        } else if (xo_md == 1) {  // rldicr
          state.gpr[ra] = rot & Mask64ToE(m_field);
        } else if (xo_md == 2) {  // rldic
          state.gpr[ra] = rot & Mask64FromB(m_field) & Mask64ToE(63u - sh);
        } else if (xo_md == 3) {  // rldimi
          const uint64_t mask = Mask64FromB(m_field) & Mask64ToE(63u - sh);
          state.gpr[ra] = (rot & mask) | (state.gpr[ra] & ~mask);
        } else {
          return unsupported();
        }
        if (rc) {
          UpdateCr0(state, static_cast<int64_t>(state.gpr[ra]));
        }
        break;
      }
      case 31: {  // Extended opcodes
        const uint32_t xo = (insn >> 1) & 0x3FFu;
        const uint32_t xo9 = xo & 0x1FFu;
        switch (xo) {
          case 0: {  // cmp
            const uint32_t crf = (rd >> 2) & 7u;
            if ((rd & 1u) != 0) {
              const int64_t a = static_cast<int64_t>(state.gpr[ra]);
              const int64_t b = static_cast<int64_t>(state.gpr[rb]);
              state.cr[crf] = {a < b ? uint8_t{1} : uint8_t{0}, a > b ? uint8_t{1} : uint8_t{0},
                               a == b ? uint8_t{1} : uint8_t{0}, state.xer.so};
            } else {
              const int32_t a = static_cast<int32_t>(state.gpr[ra]);
              const int32_t b = static_cast<int32_t>(state.gpr[rb]);
              state.cr[crf] = {a < b ? uint8_t{1} : uint8_t{0}, a > b ? uint8_t{1} : uint8_t{0},
                               a == b ? uint8_t{1} : uint8_t{0}, state.xer.so};
            }
            break;
          }
          case 19: {  // mfcr
            uint32_t packed = 0;
            for (int f = 0; f < 8; ++f) {
              packed = (packed << 4) | state.cr[f].Pack();
            }
            state.gpr[rd] = packed;
            break;
          }
          case 20: {  // lwarx
            const uint32_t ea = EffectiveAddressIndexed(state, ra, rb);
            const auto v = memory.ReadU32(ea);
            if (!v) return unmapped();
            state.gpr[rd] = *v;
            have_reservation = true;
            reservation_addr = ea;
            break;
          }
          case 21: {  // ldx
            const uint32_t ea = EffectiveAddressIndexed(state, ra, rb);
            const auto v = memory.ReadU64(ea);
            if (!v) return unmapped();
            state.gpr[rd] = *v;
            break;
          }
          case 23: {  // lwzx
            const uint32_t ea = EffectiveAddressIndexed(state, ra, rb);
            const auto v = memory.ReadU32(ea);
            if (!v) return unmapped();
            state.gpr[rd] = *v;
            break;
          }
          case 24: {  // slw
            const uint32_t sh = static_cast<uint32_t>(state.gpr[rb]) & 0x3Fu;
            const uint32_t v = sh >= 32u ? 0u : (static_cast<uint32_t>(state.gpr[rd]) << sh);
            state.gpr[ra] = v;
            if (rc) UpdateCr0(state, static_cast<int64_t>(state.gpr[ra]));
            break;
          }
          case 26: {  // cntlzw
            const uint32_t v = static_cast<uint32_t>(state.gpr[rd]);
            state.gpr[ra] = static_cast<uint64_t>(std::countl_zero(v));
            if (rc) UpdateCr0(state, static_cast<int64_t>(state.gpr[ra]));
            break;
          }
          case 27: {  // sld
            const uint32_t sh = static_cast<uint32_t>(state.gpr[rb]) & 0x7Fu;
            state.gpr[ra] = sh >= 64u ? 0ull : (state.gpr[rd] << sh);
            if (rc) UpdateCr0(state, static_cast<int64_t>(state.gpr[ra]));
            break;
          }
          case 28: {  // and
            state.gpr[ra] = state.gpr[rd] & state.gpr[rb];
            if (rc) UpdateCr0(state, static_cast<int64_t>(state.gpr[ra]));
            break;
          }
          case 32: {  // cmpl
            const uint32_t crf = (rd >> 2) & 7u;
            if ((rd & 1u) != 0) {
              const uint64_t a = state.gpr[ra];
              const uint64_t b = state.gpr[rb];
              state.cr[crf] = {a < b ? uint8_t{1} : uint8_t{0}, a > b ? uint8_t{1} : uint8_t{0},
                               a == b ? uint8_t{1} : uint8_t{0}, state.xer.so};
            } else {
              const uint32_t a = static_cast<uint32_t>(state.gpr[ra]);
              const uint32_t b = static_cast<uint32_t>(state.gpr[rb]);
              state.cr[crf] = {a < b ? uint8_t{1} : uint8_t{0}, a > b ? uint8_t{1} : uint8_t{0},
                               a == b ? uint8_t{1} : uint8_t{0}, state.xer.so};
            }
            break;
          }
          case 60: {  // andc
            state.gpr[ra] = state.gpr[rd] & ~state.gpr[rb];
            if (rc) UpdateCr0(state, static_cast<int64_t>(state.gpr[ra]));
            break;
          }
          case 87: {  // lbzx
            const uint32_t ea = EffectiveAddressIndexed(state, ra, rb);
            const auto v = memory.ReadU8(ea);
            if (!v) return unmapped();
            state.gpr[rd] = *v;
            break;
          }
          case 124: {  // nor
            state.gpr[ra] = ~(state.gpr[rd] | state.gpr[rb]);
            if (rc) UpdateCr0(state, static_cast<int64_t>(state.gpr[ra]));
            break;
          }
          case 144: {  // mtcrf
            const uint32_t crm = (insn >> 12) & 0xFFu;
            const uint32_t src = static_cast<uint32_t>(state.gpr[rd]);
            for (int f = 0; f < 8; ++f) {
              if ((crm & (0x80u >> f)) != 0) {
                state.cr[f].Unpack(src >> (28 - f * 4));
              }
            }
            break;
          }
          case 149: {  // stdx
            if (!memory.WriteU64(EffectiveAddressIndexed(state, ra, rb), state.gpr[rd])) {
              return unmapped();
            }
            break;
          }
          case 150: {  // stwcx.
            const uint32_t ea = EffectiveAddressIndexed(state, ra, rb);
            bool stored = false;
            if (have_reservation && reservation_addr == ea) {
              if (!memory.WriteU32(ea, static_cast<uint32_t>(state.gpr[rd]))) {
                return unmapped();
              }
              stored = true;
            }
            have_reservation = false;
            state.cr[0] = {0, 0, stored ? uint8_t{1} : uint8_t{0}, state.xer.so};
            break;
          }
          case 151: {  // stwx
            if (!memory.WriteU32(EffectiveAddressIndexed(state, ra, rb),
                                 static_cast<uint32_t>(state.gpr[rd]))) {
              return unmapped();
            }
            break;
          }
          case 215: {  // stbx
            if (!memory.WriteU8(EffectiveAddressIndexed(state, ra, rb),
                                static_cast<uint8_t>(state.gpr[rd]))) {
              return unmapped();
            }
            break;
          }
          case 279: {  // lhzx
            const auto v = memory.ReadU16(EffectiveAddressIndexed(state, ra, rb));
            if (!v) return unmapped();
            state.gpr[rd] = *v;
            break;
          }
          case 284: {  // eqv
            state.gpr[ra] = ~(state.gpr[rd] ^ state.gpr[rb]);
            if (rc) UpdateCr0(state, static_cast<int64_t>(state.gpr[ra]));
            break;
          }
          case 316: {  // xor
            state.gpr[ra] = state.gpr[rd] ^ state.gpr[rb];
            if (rc) UpdateCr0(state, static_cast<int64_t>(state.gpr[ra]));
            break;
          }
          case 339: {  // mfspr
            const uint32_t spr = ((insn >> 16) & 0x1Fu) | (((insn >> 11) & 0x1Fu) << 5);
            if (spr == 8) {
              state.gpr[rd] = state.lr;
            } else if (spr == 9) {
              state.gpr[rd] = state.ctr;
            } else if (spr == 1) {
              state.gpr[rd] = (static_cast<uint64_t>(state.xer.so) << 31) |
                              (static_cast<uint64_t>(state.xer.ov) << 30) |
                              (static_cast<uint64_t>(state.xer.ca) << 29);
            } else {
              return unsupported();
            }
            break;
          }
          case 343: {  // lhax
            const auto v = memory.ReadU16(EffectiveAddressIndexed(state, ra, rb));
            if (!v) return unmapped();
            state.gpr[rd] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(*v)));
            break;
          }
          case 371: {  // mftb / mftbu
            const uint32_t tbr = ((insn >> 16) & 0x1Fu) | (((insn >> 11) & 0x1Fu) << 5);
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();
            const uint64_t ticks = static_cast<uint64_t>(ns) / 20ull;  // 50 MHz Xbox 360 timebase
            if (tbr == 268u) {
              state.gpr[rd] = ticks;
            } else if (tbr == 269u) {
              state.gpr[rd] = (ticks >> 32) & 0xFFFFFFFFu;
            } else {
              return unsupported();
            }
            break;
          }
          case 407: {  // sthx
            if (!memory.WriteU16(EffectiveAddressIndexed(state, ra, rb),
                                 static_cast<uint16_t>(state.gpr[rd]))) {
              return unmapped();
            }
            break;
          }
          case 412: {  // orc
            state.gpr[ra] = state.gpr[rd] | ~state.gpr[rb];
            if (rc) UpdateCr0(state, static_cast<int64_t>(state.gpr[ra]));
            break;
          }
          case 444: {  // or / mr
            state.gpr[ra] = state.gpr[rd] | state.gpr[rb];
            if (rc) UpdateCr0(state, static_cast<int64_t>(state.gpr[ra]));
            break;
          }
          case 467: {  // mtspr
            const uint32_t spr = ((insn >> 16) & 0x1Fu) | (((insn >> 11) & 0x1Fu) << 5);
            if (spr == 8) {
              state.lr = state.gpr[rd];
            } else if (spr == 9) {
              state.ctr = state.gpr[rd];
            } else if (spr == 1) {
              state.xer.so = static_cast<uint8_t>((state.gpr[rd] >> 31) & 1u);
              state.xer.ov = static_cast<uint8_t>((state.gpr[rd] >> 30) & 1u);
              state.xer.ca = static_cast<uint8_t>((state.gpr[rd] >> 29) & 1u);
            } else {
              return unsupported();
            }
            break;
          }
          case 476: {  // nand
            state.gpr[ra] = ~(state.gpr[rd] & state.gpr[rb]);
            if (rc) UpdateCr0(state, static_cast<int64_t>(state.gpr[ra]));
            break;
          }
          case 534: {  // lwbrx
            const auto v = memory.ReadU32(EffectiveAddressIndexed(state, ra, rb));
            if (!v) return unmapped();
            state.gpr[rd] = Swap32(*v);
            break;
          }
          case 535: {  // lfsx
            double d = 0.0;
            if (!TryReadFloat32AsDouble(memory, EffectiveAddressIndexed(state, ra, rb), d)) {
              return unmapped();
            }
            state.fpr[rd] = d;
            break;
          }
          case 536: {  // srw
            const uint32_t sh = static_cast<uint32_t>(state.gpr[rb]) & 0x3Fu;
            state.gpr[ra] = sh >= 32u ? 0u : (static_cast<uint32_t>(state.gpr[rd]) >> sh);
            if (rc) UpdateCr0(state, static_cast<int64_t>(state.gpr[ra]));
            break;
          }
          case 539: {  // srd
            const uint32_t sh = static_cast<uint32_t>(state.gpr[rb]) & 0x7Fu;
            state.gpr[ra] = sh >= 64u ? 0ull : (state.gpr[rd] >> sh);
            if (rc) UpdateCr0(state, static_cast<int64_t>(state.gpr[ra]));
            break;
          }
          case 599: {  // lfdx
            double d = 0.0;
            if (!TryReadDouble(memory, EffectiveAddressIndexed(state, ra, rb), d)) {
              return unmapped();
            }
            state.fpr[rd] = d;
            break;
          }
          case 662: {  // stwbrx
            if (!memory.WriteU32(EffectiveAddressIndexed(state, ra, rb),
                                 Swap32(static_cast<uint32_t>(state.gpr[rd])))) {
              return unmapped();
            }
            break;
          }
          case 663: {  // stfsx
            if (!TryWriteDoubleAsFloat32(memory, EffectiveAddressIndexed(state, ra, rb),
                                         state.fpr[rd])) {
              return unmapped();
            }
            break;
          }
          case 727: {  // stfdx
            if (!TryWriteDouble(memory, EffectiveAddressIndexed(state, ra, rb), state.fpr[rd])) {
              return unmapped();
            }
            break;
          }
          case 790: {  // lhbrx
            const auto v = memory.ReadU16(EffectiveAddressIndexed(state, ra, rb));
            if (!v) return unmapped();
            state.gpr[rd] = Swap16(*v);
            break;
          }
          case 792: {  // sraw
            const uint32_t sh = static_cast<uint32_t>(state.gpr[rb]) & 0x3Fu;
            const int32_t v = static_cast<int32_t>(state.gpr[rd]);
            const int32_t out = sh >= 32u ? (v < 0 ? -1 : 0) : (v >> sh);
            state.xer.ca =
                (v < 0 && sh > 0 && ((static_cast<uint32_t>(v) & ((sh >= 32u ? 0xFFFFFFFFu : ((1u << sh) - 1u)))) != 0))
                    ? 1
                    : 0;
            state.gpr[ra] = static_cast<uint64_t>(static_cast<int64_t>(out));
            if (rc) UpdateCr0(state, static_cast<int64_t>(state.gpr[ra]));
            break;
          }
          case 824: {  // srawi
            const uint32_t sh = rb;
            const int32_t v = static_cast<int32_t>(state.gpr[rd]);
            const int32_t out = (sh == 0) ? v : (v >> sh);
            state.xer.ca = (v < 0 && sh > 0 && ((static_cast<uint32_t>(v) & ((1u << sh) - 1u)) != 0)) ? 1 : 0;
            state.gpr[ra] = static_cast<uint64_t>(static_cast<int64_t>(out));
            if (rc) UpdateCr0(state, static_cast<int64_t>(state.gpr[ra]));
            break;
          }
          case 918: {  // sthbrx
            if (!memory.WriteU16(EffectiveAddressIndexed(state, ra, rb),
                                 Swap16(static_cast<uint16_t>(state.gpr[rd])))) {
              return unmapped();
            }
            break;
          }
          case 922: {  // extsh
            state.gpr[ra] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(state.gpr[rd])));
            if (rc) UpdateCr0(state, static_cast<int64_t>(state.gpr[ra]));
            break;
          }
          case 954: {  // extsb
            state.gpr[ra] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(state.gpr[rd])));
            if (rc) UpdateCr0(state, static_cast<int64_t>(state.gpr[ra]));
            break;
          }
          case 986: {  // extsw
            state.gpr[ra] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(state.gpr[rd])));
            if (rc) UpdateCr0(state, static_cast<int64_t>(state.gpr[ra]));
            break;
          }
          case 598:   // sync
          case 854:   // eieio
          case 982:   // icbi
            break;
          case 1014: {  // dcbz
            const uint32_t ea = EffectiveAddressIndexed(state, ra, rb) & ~31u;
            for (uint32_t off = 0; off < 32u; off += 8u) {
              if (!memory.WriteU64(ea + off, 0ull)) {
                return unmapped();
              }
            }
            break;
          }
          default: {
            // 9-bit XO instructions (OE bit is bit 21)
            switch (xo9) {
              case 8: {  // subfc
                const uint64_t a = state.gpr[ra];
                const uint64_t b = state.gpr[rb];
                const uint64_t out = b - a;
                state.xer.ca = (b >= a) ? 1 : 0;
                state.gpr[rd] = out;
                if (rc) UpdateCr0(state, static_cast<int64_t>(out));
                break;
              }
              case 10: {  // addc
                const uint64_t a = state.gpr[ra];
                const uint64_t b = state.gpr[rb];
                const uint64_t out = a + b;
                state.xer.ca = (out < a) ? 1 : 0;
                state.gpr[rd] = out;
                if (rc) UpdateCr0(state, static_cast<int64_t>(out));
                break;
              }
              case 40: {  // subf
                const uint64_t out = state.gpr[rb] - state.gpr[ra];
                state.gpr[rd] = out;
                if (rc) UpdateCr0(state, static_cast<int64_t>(out));
                break;
              }
              case 104: {  // neg
                const uint64_t out = static_cast<uint64_t>(-static_cast<int64_t>(state.gpr[ra]));
                state.gpr[rd] = out;
                if (rc) UpdateCr0(state, static_cast<int64_t>(out));
                break;
              }
              case 136: {  // subfe
                const uint64_t a = ~state.gpr[ra];
                const uint64_t b = state.gpr[rb];
                const uint64_t sum1 = a + b;
                const uint64_t sum2 = sum1 + state.xer.ca;
                state.xer.ca = (sum1 < a || sum2 < sum1) ? 1 : 0;
                state.gpr[rd] = sum2;
                if (rc) UpdateCr0(state, static_cast<int64_t>(sum2));
                break;
              }
              case 138: {  // adde
                const uint64_t a = state.gpr[ra];
                const uint64_t b = state.gpr[rb];
                const uint64_t sum1 = a + b;
                const uint64_t sum2 = sum1 + state.xer.ca;
                state.xer.ca = (sum1 < a || sum2 < sum1) ? 1 : 0;
                state.gpr[rd] = sum2;
                if (rc) UpdateCr0(state, static_cast<int64_t>(sum2));
                break;
              }
              case 200: {  // subfze
                const uint64_t a = ~state.gpr[ra];
                const uint64_t out = a + state.xer.ca;
                state.xer.ca = (out < a) ? 1 : 0;
                state.gpr[rd] = out;
                if (rc) UpdateCr0(state, static_cast<int64_t>(out));
                break;
              }
              case 202: {  // addze
                const uint64_t a = state.gpr[ra];
                const uint64_t out = a + state.xer.ca;
                state.xer.ca = (out < a) ? 1 : 0;
                state.gpr[rd] = out;
                if (rc) UpdateCr0(state, static_cast<int64_t>(out));
                break;
              }
              case 235: {  // mullw
                const int64_t out = static_cast<int64_t>(static_cast<int32_t>(state.gpr[ra])) *
                                    static_cast<int64_t>(static_cast<int32_t>(state.gpr[rb]));
                state.gpr[rd] = static_cast<uint64_t>(out);
                if (rc) UpdateCr0(state, out);
                break;
              }
              case 266: {  // add
                const uint64_t out = state.gpr[ra] + state.gpr[rb];
                state.gpr[rd] = out;
                if (rc) UpdateCr0(state, static_cast<int64_t>(out));
                break;
              }
              case 459: {  // divwu
                const uint32_t denom = static_cast<uint32_t>(state.gpr[rb]);
                if (denom == 0) return unsupported();
                state.gpr[rd] = static_cast<uint32_t>(state.gpr[ra]) / denom;
                if (rc) UpdateCr0(state, static_cast<int64_t>(state.gpr[rd]));
                break;
              }
              case 491: {  // divw
                const int32_t denom = static_cast<int32_t>(state.gpr[rb]);
                if (denom == 0) return unsupported();
                state.gpr[rd] = static_cast<uint64_t>(
                    static_cast<int64_t>(static_cast<int32_t>(state.gpr[ra]) / denom));
                if (rc) UpdateCr0(state, static_cast<int64_t>(state.gpr[rd]));
                break;
              }
              default:
                return unsupported();
            }
            break;
          }
        }
        break;
      }
      case 32:    // lwz
      case 33: {  // lwzu
        const uint32_t ea = EffectiveAddressZeroOrReg(state, ra, SignExt16(insn));
        const auto v = memory.ReadU32(ea);
        if (!v) return unmapped();
        state.gpr[rd] = *v;
        if (op == 33 && ra != 0) state.gpr[ra] = ea;
        break;
      }
      case 34:    // lbz
      case 35: {  // lbzu
        const uint32_t ea = EffectiveAddressZeroOrReg(state, ra, SignExt16(insn));
        const auto v = memory.ReadU8(ea);
        if (!v) return unmapped();
        state.gpr[rd] = *v;
        if (op == 35 && ra != 0) state.gpr[ra] = ea;
        break;
      }
      case 36:    // stw
      case 37: {  // stwu
        const uint32_t ea = EffectiveAddressZeroOrReg(state, ra, SignExt16(insn));
        if (!memory.WriteU32(ea, static_cast<uint32_t>(state.gpr[rd]))) return unmapped();
        if (op == 37 && ra != 0) state.gpr[ra] = ea;
        break;
      }
      case 38:    // stb
      case 39: {  // stbu
        const uint32_t ea = EffectiveAddressZeroOrReg(state, ra, SignExt16(insn));
        if (!memory.WriteU8(ea, static_cast<uint8_t>(state.gpr[rd]))) return unmapped();
        if (op == 39 && ra != 0) state.gpr[ra] = ea;
        break;
      }
      case 40:    // lhz
      case 41: {  // lhzu
        const uint32_t ea = EffectiveAddressZeroOrReg(state, ra, SignExt16(insn));
        const auto v = memory.ReadU16(ea);
        if (!v) return unmapped();
        state.gpr[rd] = *v;
        if (op == 41 && ra != 0) state.gpr[ra] = ea;
        break;
      }
      case 42:    // lha
      case 43: {  // lhau
        const uint32_t ea = EffectiveAddressZeroOrReg(state, ra, SignExt16(insn));
        const auto v = memory.ReadU16(ea);
        if (!v) return unmapped();
        state.gpr[rd] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(*v)));
        if (op == 43 && ra != 0) state.gpr[ra] = ea;
        break;
      }
      case 44:    // sth
      case 45: {  // sthu
        const uint32_t ea = EffectiveAddressZeroOrReg(state, ra, SignExt16(insn));
        if (!memory.WriteU16(ea, static_cast<uint16_t>(state.gpr[rd]))) return unmapped();
        if (op == 45 && ra != 0) state.gpr[ra] = ea;
        break;
      }
      case 48:    // lfs
      case 49: {  // lfsu
        const uint32_t ea = EffectiveAddressZeroOrReg(state, ra, SignExt16(insn));
        double d = 0.0;
        if (!TryReadFloat32AsDouble(memory, ea, d)) return unmapped();
        state.fpr[rd] = d;
        if (op == 49 && ra != 0) state.gpr[ra] = ea;
        break;
      }
      case 50:    // lfd
      case 51: {  // lfdu
        const uint32_t ea = EffectiveAddressZeroOrReg(state, ra, SignExt16(insn));
        double d = 0.0;
        if (!TryReadDouble(memory, ea, d)) return unmapped();
        state.fpr[rd] = d;
        if (op == 51 && ra != 0) state.gpr[ra] = ea;
        break;
      }
      case 52:    // stfs
      case 53: {  // stfsu
        const uint32_t ea = EffectiveAddressZeroOrReg(state, ra, SignExt16(insn));
        if (!TryWriteDoubleAsFloat32(memory, ea, state.fpr[rd])) return unmapped();
        if (op == 53 && ra != 0) state.gpr[ra] = ea;
        break;
      }
      case 54:    // stfd
      case 55: {  // stfdu
        const uint32_t ea = EffectiveAddressZeroOrReg(state, ra, SignExt16(insn));
        if (!TryWriteDouble(memory, ea, state.fpr[rd])) return unmapped();
        if (op == 55 && ra != 0) state.gpr[ra] = ea;
        break;
      }
      case 58: {  // ld / ldu / lwa
        const uint32_t ea = EffectiveAddressZeroOrReg(state, ra, SignExt16(insn & 0xFFFCu));
        const uint32_t ds_xo = insn & 3u;
        if (ds_xo == 0 || ds_xo == 1) {  // ld / ldu
          const auto v = memory.ReadU64(ea);
          if (!v) return unmapped();
          state.gpr[rd] = *v;
          if (ds_xo == 1 && ra != 0) state.gpr[ra] = ea;
        } else if (ds_xo == 2) {  // lwa
          const auto v = memory.ReadU32(ea);
          if (!v) return unmapped();
          state.gpr[rd] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(*v)));
        } else {
          return unsupported();
        }
        break;
      }
      case 59: {  // Single-precision floating-point arithmetic
        const uint32_t xo5 = (insn >> 1) & 0x1Fu;
        const uint32_t frc = (insn >> 6) & 0x1Fu;
        auto set_f32 = [&](double v) { state.fpr[rd] = static_cast<double>(static_cast<float>(v)); };
        switch (xo5) {
          case 18:  // fdivs
            set_f32(state.fpr[ra] / state.fpr[rb]);
            break;
          case 20:  // fsubs
            set_f32(state.fpr[ra] - state.fpr[rb]);
            break;
          case 21:  // fadds
            set_f32(state.fpr[ra] + state.fpr[rb]);
            break;
          case 22:  // fsqrts
            set_f32(std::sqrt(state.fpr[rb]));
            break;
          case 25:  // fmuls
            set_f32(state.fpr[ra] * state.fpr[frc]);
            break;
          case 28:  // fmsubs
            set_f32(state.fpr[ra] * state.fpr[frc] - state.fpr[rb]);
            break;
          case 29:  // fmadds
            set_f32(state.fpr[ra] * state.fpr[frc] + state.fpr[rb]);
            break;
          case 30:  // fnmsubs
            set_f32(-(state.fpr[ra] * state.fpr[frc] - state.fpr[rb]));
            break;
          case 31:  // fnmadds
            set_f32(-(state.fpr[ra] * state.fpr[frc] + state.fpr[rb]));
            break;
          default:
            return unsupported();
        }
        break;
      }
      case 62: {  // std / stdu
        const uint32_t ds_xo = insn & 3u;
        if (ds_xo > 1) return unsupported();
        const uint32_t ea = EffectiveAddressZeroOrReg(state, ra, SignExt16(insn & 0xFFFCu));
        if (!memory.WriteU64(ea, state.gpr[rd])) return unmapped();
        if (ds_xo == 1 && ra != 0) state.gpr[ra] = ea;
        break;
      }
      case 63: {
        const uint32_t xo = (insn >> 1) & 0x3FFu;
        const uint32_t xo5 = (insn >> 1) & 0x1Fu;
        const uint32_t frc = (insn >> 6) & 0x1Fu;
        switch (xo) {
          case 0:   // fcmpu
          case 32:  // fcmpo
            UpdateFloatCompare(state, (rd >> 2) & 7u, state.fpr[ra], state.fpr[rb]);
            break;
          case 12:  // frsp
            state.fpr[rd] = static_cast<double>(static_cast<float>(state.fpr[rb]));
            break;
          case 14:  // fctiw
          case 15: {  // fctiwz
            const uint64_t bits = FloatToInt64BitsWord(state.fpr[rb], xo == 15);
            std::memcpy(&state.fpr[rd], &bits, sizeof(bits));
            break;
          }
          case 22:  // fsqrt
            state.fpr[rd] = std::sqrt(state.fpr[rb]);
            break;
          case 40: {  // fneg
            uint64_t bits = 0;
            std::memcpy(&bits, &state.fpr[rb], sizeof(bits));
            bits ^= (1ull << 63);
            std::memcpy(&state.fpr[rd], &bits, sizeof(bits));
            break;
          }
          case 72:  // fmr
            state.fpr[rd] = state.fpr[rb];
            break;
          case 136: {  // fnabs
            uint64_t bits = 0;
            std::memcpy(&bits, &state.fpr[rb], sizeof(bits));
            bits |= (1ull << 63);
            std::memcpy(&state.fpr[rd], &bits, sizeof(bits));
            break;
          }
          case 264: {  // fabs
            uint64_t bits = 0;
            std::memcpy(&bits, &state.fpr[rb], sizeof(bits));
            bits &= ~(1ull << 63);
            std::memcpy(&state.fpr[rd], &bits, sizeof(bits));
            break;
          }
          case 583:  // mffs
            state.fpr[rd] = 0.0;
            break;
          case 134:  // mtfsfi
          case 711:  // mtfsf
            break;
          default:
            switch (xo5) {
              case 18:  // fdiv
                state.fpr[rd] = state.fpr[ra] / state.fpr[rb];
                break;
              case 20:  // fsub
                state.fpr[rd] = state.fpr[ra] - state.fpr[rb];
                break;
              case 21:  // fadd
                state.fpr[rd] = state.fpr[ra] + state.fpr[rb];
                break;
              case 23:  // fsel
                state.fpr[rd] = (state.fpr[ra] >= 0.0) ? state.fpr[frc] : state.fpr[rb];
                break;
              case 25:  // fmul
                state.fpr[rd] = state.fpr[ra] * state.fpr[frc];
                break;
              case 28:  // fmsub
                state.fpr[rd] = state.fpr[ra] * state.fpr[frc] - state.fpr[rb];
                break;
              case 29:  // fmadd
                state.fpr[rd] = state.fpr[ra] * state.fpr[frc] + state.fpr[rb];
                break;
              case 30:  // fnmsub
                state.fpr[rd] = -(state.fpr[ra] * state.fpr[frc] - state.fpr[rb]);
                break;
              case 31:  // fnmadd
                state.fpr[rd] = -(state.fpr[ra] * state.fpr[frc] + state.fpr[rb]);
                break;
              default:
                return unsupported();
            }
            break;
        }
        break;
      }
      default:
        return unsupported();
    }

    state.pc = next_pc;
  }

  state.lr = outer_lr;
  res.status = InterpretStatus::kStepLimitExceeded;
  res.pc = state.pc;
  return res;
}

}  // namespace wos::hooks::ppc_interp
