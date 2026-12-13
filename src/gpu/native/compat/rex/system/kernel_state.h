#pragma once

#include <rex/kernel/guest_memory.h>
#include <rex/kernel/memory_view.h>
#include <rex/kernel/title_runtime.h>
#include <rex/memory/mapped_ptr.h>
#include <rex/types.h>

namespace rex::system {

class MemoryCompat final {
 public:
  explicit MemoryCompat(rex::kernel::TitleRuntime* rt) : runtime_(rt) {}

  u8* virtual_membase() const {
    return runtime_ ? runtime_->GetMembase().GetBase() : nullptr;
  }

  template <typename T>
  T TranslateVirtual(u32 guest_address) const {
    if (!runtime_) {
      return nullptr;
    }
    return runtime_->GetMembase().TranslateVirtual<T>(guest_address);
  }

  template <typename T>
  T TranslatePhysical(u32 physical_address) const {
    if (!runtime_) {
      return nullptr;
    }
    // In ReXGlue SDK address space, physical 0x00000000..0x1FFFFFFF aliases at 0xA0000000.
    return runtime_->GetMembase().TranslateVirtual<T>(0xA0000000u + (physical_address & 0x1FFFFFFFu));
  }

 private:
  rex::kernel::TitleRuntime* runtime_ = nullptr;
};

class KernelStateCompat final {
 public:
  explicit KernelStateCompat(rex::kernel::TitleRuntime* rt) : runtime_(rt), mem_(rt) {}

  const MemoryCompat* memory() const { return runtime_ ? &mem_ : nullptr; }
  MemoryCompat* memory() { return runtime_ ? &mem_ : nullptr; }

 private:
  rex::kernel::TitleRuntime* runtime_ = nullptr;
  MemoryCompat mem_;
};

inline KernelStateCompat* kernel_state() {
  thread_local KernelStateCompat compat(nullptr);
  compat = KernelStateCompat(rex::kernel::GetProcessRuntime());
  return rex::kernel::GetProcessRuntime() ? &compat : nullptr;
}

}  // namespace rex::system

#define REX_KERNEL_STATE() ::rex::system::kernel_state()
