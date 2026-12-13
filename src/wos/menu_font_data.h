// The one vector face the native menu draws with, compiled into the binary.
//
// CMake reads assets/fonts/ChakraPetch-Regular.ttf (SIL Open Font License 1.1, the licence sits
// next to it) and writes it here as a byte array, the same way the touch sprite atlas is embedded.
// Keeping the bytes in the binary means the Android build, the desktop build and the tests all use
// the same face: no system font can change the menu's look, and no APK asset plumbing is needed.

#pragma once

#include <span>

namespace wos::ui {

/** TrueType bytes of the bundled menu face. */
std::span<const unsigned char> MenuFontTtf();

}  // namespace wos::ui
