#pragma once

#include <cstdint>

namespace eot::gpu {

struct TouchPromptSheet {
  uint64_t hash;
  uint32_t size;
  const uint8_t* data;
};

bool IsPromptSheetHash(uint64_t hash);
const TouchPromptSheet* FindTouchPromptSheet(uint64_t hash, uint32_t size);

}  // namespace eot::gpu
