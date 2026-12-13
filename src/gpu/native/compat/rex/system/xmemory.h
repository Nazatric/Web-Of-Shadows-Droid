#pragma once

#include <rex/kernel/heap.h>
#include <rex/memory/mapped_ptr.h>

namespace rex::memory {

using HeapAllocationInfo = rex::kernel::HeapAllocation;
using rex::kernel::kMemoryAllocationCommit;
using rex::kernel::kMemoryProtectNoAccess;
using rex::kernel::kMemoryProtectRead;

}  // namespace rex::memory
