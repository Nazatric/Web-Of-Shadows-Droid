// Diagnostics from the touch model without a dependency on the emulator. The touch model compiles
// in the unit tests with the standard library alone (see tests/touch_test.cpp), so it cannot call
// the SDK logger directly; the app installs a sink at start-up and the tests leave it empty.

#pragma once

#include <string_view>

namespace wos::touch {

using DiagSink = void (*)(std::string_view message);

/** The installed sink; null until the app sets one. */
inline DiagSink& Diag() {
  static DiagSink sink = nullptr;
  return sink;
}

/** Sends one line to the sink, if any. */
inline void ReportDiag(std::string_view message) {
  if (Diag() != nullptr) {
    Diag()(message);
  }
}

}  // namespace wos::touch
