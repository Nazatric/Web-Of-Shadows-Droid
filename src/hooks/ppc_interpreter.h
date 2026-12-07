// Clean-room scalar PowerPC interpreter for unindexed guest leaf functions reached through
// indirect calls. Written directly against the PowerPC ISA (Book I/II) with no host-ABI hacks so it
// compiles standalone in host unit tests as well as inside the ReXGlue runtime.

#pragma once

#include <cstdint>
#include <optional>

namespace wos::hooks::ppc_interp {

struct GuestCrField {
  uint8_t lt = 0;
  uint8_t gt = 0;
  uint8_t eq = 0;
  uint8_t so = 0;

  bool TestBit(uint32_t bit) const noexcept {
    switch (bit & 3u) {
      case 0:
        return lt != 0;
      case 1:
        return gt != 0;
      case 2:
        return eq != 0;
      default:
        return so != 0;
    }
  }

  uint32_t Pack() const noexcept {
    return (static_cast<uint32_t>(lt != 0) << 3) | (static_cast<uint32_t>(gt != 0) << 2) |
           (static_cast<uint32_t>(eq != 0) << 1) | static_cast<uint32_t>(so != 0);
  }

  void Unpack(uint32_t nibble) noexcept {
    lt = static_cast<uint8_t>((nibble >> 3) & 1u);
    gt = static_cast<uint8_t>((nibble >> 2) & 1u);
    eq = static_cast<uint8_t>((nibble >> 1) & 1u);
    so = static_cast<uint8_t>(nibble & 1u);
  }
};

struct GuestState {
  uint64_t gpr[32]{};
  double fpr[32]{};
  uint64_t lr = 0;
  uint64_t ctr = 0;
  struct {
    uint8_t so = 0;
    uint8_t ov = 0;
    uint8_t ca = 0;
  } xer{};
  GuestCrField cr[8]{};
  uint32_t pc = 0;
};

class GuestMemoryInterface {
 public:
  virtual ~GuestMemoryInterface() = default;

  virtual std::optional<uint8_t> ReadU8(uint32_t addr) const = 0;
  virtual std::optional<uint16_t> ReadU16(uint32_t addr) const = 0;
  virtual std::optional<uint32_t> ReadU32(uint32_t addr) const = 0;
  virtual std::optional<uint64_t> ReadU64(uint32_t addr) const = 0;

  virtual bool WriteU8(uint32_t addr, uint8_t value) const = 0;
  virtual bool WriteU16(uint32_t addr, uint16_t value) const = 0;
  virtual bool WriteU32(uint32_t addr, uint32_t value) const = 0;
  virtual bool WriteU64(uint32_t addr, uint64_t value) const = 0;

  /** Invokes a host-compiled function if one covers `target`; false to interpret inline. */
  virtual bool CallCompiled(uint32_t target, GuestState& state) const {
    (void)target;
    (void)state;
    return false;
  }
};

enum class InterpretStatus {
  kReturned,
  kUnmappedFetch,
  kUnmappedAccess,
  kUnsupportedInstruction,
  kStepLimitExceeded,
  kCallDepthExceeded,
};

struct InterpretResult {
  InterpretStatus status = InterpretStatus::kReturned;
  uint32_t pc = 0;
  uint32_t opcode = 0;
  uint32_t steps = 0;
};

/** Executes PowerPC code starting at `entry_pc` until it returns to the entry LR or faults. */
InterpretResult InterpretFunction(GuestState& state, const GuestMemoryInterface& memory,
                                  uint32_t entry_pc, uint32_t max_steps = 4096,
                                  uint32_t max_call_depth = 16);

}  // namespace wos::hooks::ppc_interp
