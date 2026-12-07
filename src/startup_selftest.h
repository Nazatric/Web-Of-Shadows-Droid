#pragma once

namespace wos {

// Logs what the process's allocation entry points resolve to and exercises the allocation pattern of
// rex::CLIArgList::Parse before the entry point calls it. Every line goes to logcat under the tag
// "WoS" and, when --wos-host-root is among the arguments, to <host root>/LOGS/startup.log. A no-op
// away from Android.
void LogStartupSelfTest(int argc, char* argv[]) noexcept;

}  // namespace wos
