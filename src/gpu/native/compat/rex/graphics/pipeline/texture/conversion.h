#pragma once

#include <rex/xenos/texture.h>

namespace rex::graphics::texture_conversion {

using UntileInfo = ::rex::xenos::UntileRegion;
using ::rex::xenos::ConvertTexelCTX1ToR8G8;
using ::rex::xenos::ConvertTexelDXT3AToDXT3;
using ::rex::xenos::CopySwapBlock;
using ::rex::xenos::Untile;

}  // namespace rex::graphics::texture_conversion
