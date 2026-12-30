#pragma once

#include <cstdint>

namespace eot::gpu {

struct TouchPromptSheet {
  uint64_t hash;
  uint32_t size;
  const uint8_t* data;
};

bool IsPromptSheetHash(uint64_t hash);
// mode: 0 = Xbox 360 (unused here), 1 = Touch Gameplay (Spidey action icons),
//       2 = Touch Menus/Upgrades/Pause/Main Menu (clean UI navigation glyphs).
const TouchPromptSheet* FindTouchPromptSheet(uint64_t hash, uint32_t size, int mode = 1);

}  // namespace eot::gpu
