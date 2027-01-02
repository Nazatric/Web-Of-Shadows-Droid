// Embedded custom translation tables (compiled in from src/wos/lang_*.bin).
#pragma once

#include <cstddef>

namespace wos::lang {

/** NUL-terminated Latin-1 strings, 5050 entries, for pt-BR globaltext override. */
const unsigned char* PtBrData() noexcept;
std::size_t PtBrSize() noexcept;

}  // namespace wos::lang
