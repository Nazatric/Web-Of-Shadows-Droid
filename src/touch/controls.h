// The process-wide touch state: the listener feeds it, the HID driver reads it, the overlay draws
// it and the layout editor edits it.

#pragma once

#include "touch/state.h"

namespace wos::touch {

ControlState& Controls();

}  // namespace wos::touch
