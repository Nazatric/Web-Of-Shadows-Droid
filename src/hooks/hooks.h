// Guest-side fixes for the title. Two kinds:
//
// - Link-time hooks: strong definitions of generated function symbols that replace the weak ones
//   codegen emits (the SDK's hooks documentation). hash_table.cpp is one.
// - Runtime hooks: registered when the title loads. unresolved.cpp registers the handler for
//   indirect calls that reach no recompiled function, which SDK patch 0004 adds.

#pragma once

#include <rex/kernel/title_runtime.h>

namespace wos::hooks {

/** Registers the runtime hooks. Call after TitleRuntime::Load and before Launch. */
void Install(rex::kernel::TitleRuntime& title);

/** Removes them. Call after the title unloaded. */
void Remove();

}  // namespace wos::hooks
