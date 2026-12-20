// Renderer debug hook stub. WoS has no free camera; draws are never forced
// two-sided.
#pragma once

namespace eot::debug {
inline bool FreecamDrawTwoSided() { return false; }
}
