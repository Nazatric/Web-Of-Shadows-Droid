#pragma once

#include <rex/xenos/texture.h>

namespace rex::graphics::texture_util {

using TextureGuestLayout = ::rex::xenos::GuestTextureLayout;
using ::rex::xenos::GetClampModesForDimension;
using ::rex::xenos::GetGuestTextureLayout;
using ::rex::xenos::GetPackedMipOffset;
using ::rex::xenos::GetTiledAddressUpperBound3D;
using ::rex::xenos::GetTiledOffset2D;
using ::rex::xenos::GetTiledOffset3D;
using ::rex::xenos::SwizzleSigns;

}  // namespace rex::graphics::texture_util
