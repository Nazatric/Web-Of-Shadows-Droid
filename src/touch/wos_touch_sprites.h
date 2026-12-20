#pragma once

#include <cstdint>
#include <span>
#include <string_view>

#include "touch/sprites.h"

namespace wos::touch::wos_sprites {

extern const uint32_t kAtlasWidth;
extern const uint32_t kAtlasHeight;

std::span<const sprites::Sprite> All();
const sprites::Sprite* Find(std::string_view name);

/** Embedded RGBA PNG bytes for src/touch/wos_touch_atlas.png. */
std::span<const unsigned char> AtlasPng();

}  // namespace wos::touch::wos_sprites
