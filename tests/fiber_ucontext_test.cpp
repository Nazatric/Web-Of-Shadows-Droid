// Tests the arm64 fiber context switch the SDK patches add for Android (patch 0007:
// third_party/rexglue-sdk/src/base/fiber_ucontext_aarch64.*). It runs on a Linux arm64 host, where
// the same kernel struct sigcontext lies under ucontext_t, so the switch under test is the one
// Android runs: the register save and resume, the stack an entry starts on, the uc_link
// continuation and the exit when a fiber returns without one. The sigprocmask part is POSIX on
// both. What it cannot cover is the Android runtime around the switch.

#include <sys/wait.h>
#include <unistd.h>

#if defined(__aarch64__)
// The switch under test.
#include "base/fiber_ucontext_aarch64.h"
#define WOS_FIBER_SWITCH_UNDER_TEST 1
#elif defined(__x86_64__) && defined(__linux__) && __has_include(<ucontext.h>)
// A run of this test's logic on x86_64 against glibc's own functions, so the test itself is
// checked on a desktop; the switch under test is the arm64 one.
#include <ucontext.h>
#define WOS_FIBER_SWITCH_UNDER_TEST 0
#else
#error "this test runs on arm64 (the switch under test) or x86_64 (the test's own logic)"
#endif

#include <cstdarg>
#include <cstdint>
#include <cstdlib>

#if !WOS_FIBER_SWITCH_UNDER_TEST
namespace shim {
inline int GetContext(ucontext_t* ucp) { return getcontext(ucp); }
inline int SwapContext(ucontext_t* save, const ucontext_t* load) {
  return swapcontext(save, const_cast<ucontext_t*>(load));
}
inline void MakeContext(ucontext_t* ucp, void (*func)(), int argc, ...) {
  getcontext(ucp);  // glibc's makecontext expects the state getcontext leaves (the FPU state pointer)
  va_list args;
  va_start(args, argc);
  switch (argc) {
    case 0: makecontext(ucp, func, 0); break;
    case 10: {
      std::uint64_t a[10];
      for (auto& value : a) value = va_arg(args, std::uint64_t);
      makecontext(ucp, func, 10, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9]);
      break;
    }
    default: std::abort();
  }
  va_end(args);
}
}  // namespace shim
#endif

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <signal.h>

namespace {

#if WOS_FIBER_SWITCH_UNDER_TEST
using rex::platform::fiber_ucontext::GetContext;
using rex::platform::fiber_ucontext::MakeContext;
using rex::platform::fiber_ucontext::SwapContext;
#else
using shim::GetContext;
using shim::MakeContext;
using shim::SwapContext;
#endif

constexpr int kCheckFailed = 1;

int g_failures = 0;

void Check(bool condition, const char* what) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_failures;
  }
}

// A stack for a fiber: 64 KiB, as the SDK's kernel gives guest fibers.
struct alignas(16) FiberStack {
  std::byte bytes[64 * 1024];
};

// Test 1: values live in callee-saved registers survive a round trip through the switch, which
// the compiler cannot move to memory because they are written and read in assembly. x19..x26 hold
// 1001..1008 and d8..d15 hold 2001..2008 across a switch to the other context and back.
ucontext_t* g_fiber_context;
ucontext_t* g_main_context;

extern "C" void SwitchToMainAndBack() {
  SwapContext(g_fiber_context, g_main_context);
}

__attribute__((noinline)) bool CalleeSavedRegistersSurviveSwitch() {
#if !WOS_FIBER_SWITCH_UNDER_TEST
  SwitchToMainAndBack();
  return true;
#else
  const int failures_before = g_failures;
  std::uint64_t gpr_sum = 0;
  std::uint64_t fpr_sum = 0;
  __asm__ volatile(
      // The caller's callee-saved registers: this function borrows them.
      "stp x19, x20, [sp, #-144]!\n\t"
      "stp x21, x22, [sp, #16]\n\t"
      "stp x23, x24, [sp, #32]\n\t"
      "stp x25, x26, [sp, #48]\n\t"
      "stp x27, x28, [sp, #64]\n\t"
      "stp d8, d9, [sp, #80]\n\t"
      "stp d10, d11, [sp, #96]\n\t"
      "stp d12, d13, [sp, #112]\n\t"
      "stp d14, d15, [sp, #128]\n\t"
      // The two result slots, kept in registers the call preserves.
      "mov x27, %[gpr_sum]\n\t"
      "mov x28, %[fpr_sum]\n\t"
      // The values under test.
      "mov x19, #1001\n\t"
      "mov x20, #1002\n\t"
      "mov x21, #1003\n\t"
      "mov x22, #1004\n\t"
      "mov x23, #1005\n\t"
      "mov x24, #1006\n\t"
      "mov x25, #1007\n\t"
      "mov x26, #1008\n\t"
      "mov x9, #2001\n\t"
      "fmov d8, x9\n\t"
      "mov x9, #2002\n\t"
      "fmov d9, x9\n\t"
      "mov x9, #2003\n\t"
      "fmov d10, x9\n\t"
      "mov x9, #2004\n\t"
      "fmov d11, x9\n\t"
      "mov x9, #2005\n\t"
      "fmov d12, x9\n\t"
      "mov x9, #2006\n\t"
      "fmov d13, x9\n\t"
      "mov x9, #2007\n\t"
      "fmov d14, x9\n\t"
      "mov x9, #2008\n\t"
      "fmov d15, x9\n\t"
      // Away and back.
      "bl SwitchToMainAndBack\n\t"
      // Sums of what came back.
      "add x0, x19, x20\n\t"
      "add x0, x0, x21\n\t"
      "add x0, x0, x22\n\t"
      "add x0, x0, x23\n\t"
      "add x0, x0, x24\n\t"
      "add x0, x0, x25\n\t"
      "add x0, x0, x26\n\t"
      "str x0, [x27]\n\t"
      "fmov x1, d8\n\t"
      "fmov x2, d9\n\t"
      "add x1, x1, x2\n\t"
      "fmov x2, d10\n\t"
      "add x1, x1, x2\n\t"
      "fmov x2, d11\n\t"
      "add x1, x1, x2\n\t"
      "fmov x2, d12\n\t"
      "add x1, x1, x2\n\t"
      "fmov x2, d13\n\t"
      "add x1, x1, x2\n\t"
      "fmov x2, d14\n\t"
      "add x1, x1, x2\n\t"
      "fmov x2, d15\n\t"
      "add x1, x1, x2\n\t"
      "str x1, [x28]\n\t"
      // The caller's registers back.
      "ldp d14, d15, [sp, #128]\n\t"
      "ldp d12, d13, [sp, #112]\n\t"
      "ldp d10, d11, [sp, #96]\n\t"
      "ldp d8, d9, [sp, #80]\n\t"
      "ldp x27, x28, [sp, #64]\n\t"
      "ldp x25, x26, [sp, #48]\n\t"
      "ldp x23, x24, [sp, #32]\n\t"
      "ldp x21, x22, [sp, #16]\n\t"
      "ldp x19, x20, [sp], #144\n\t"
      : : [gpr_sum] "r"(&gpr_sum), [fpr_sum] "r"(&fpr_sum)
      : "x0", "x1", "x2", "x9", "x19", "x20", "x21", "x22", "x23", "x24", "x25", "x26", "x27",
        "x28", "x30", "d8", "d9", "d10", "d11", "d12", "d13", "d14", "d15", "memory", "cc");
  Check(gpr_sum == 1001 + 1002 + 1003 + 1004 + 1005 + 1006 + 1007 + 1008,
        "x19..x26 came back through the switch");
  Check(fpr_sum == 2001 + 2002 + 2003 + 2004 + 2005 + 2006 + 2007 + 2008,
        "d8..d15 came back through the switch");
  return g_failures == failures_before;
#endif
}

int g_fiber_visits = 0;
bool g_registers_survived = true;
bool g_fiber_has_usr2 = false;
bool g_fiber_has_usr1 = false;

// The fiber body: each visit checks the registers, notes the signal mask, and returns to main.
void TestFiber() {
  for (int i = 0; i < 50; ++i) {
    if (i == 0) {
      // The fiber's own mask, which must travel with its context and never leak into main's.
      sigset_t mask;
      sigemptyset(&mask);
      sigaddset(&mask, SIGUSR2);
      sigprocmask(SIG_BLOCK, &mask, nullptr);
    }
    g_registers_survived = CalleeSavedRegistersSurviveSwitch() && g_registers_survived;
    ++g_fiber_visits;
    sigset_t mask;
    sigprocmask(SIG_BLOCK, nullptr, &mask);
    g_fiber_has_usr2 = sigismember(&mask, SIGUSR2) == 1;
    g_fiber_has_usr1 = sigismember(&mask, SIGUSR1) == 1;
    SwapContext(g_fiber_context, g_main_context);
  }
}

// Test 2: a fiber whose function returns continues in uc_link.
int g_returned_fiber_ran = 0;
ucontext_t g_link_target;

void ReturningFiber() {
  ++g_returned_fiber_ran;
  // Returns to the entry stub, which continues in uc_link: g_link_target.
}

// Test 3: arguments placed by MakeContext arrive in x0..x7.
std::uint64_t g_args[10];
int g_arg_count = 0;

void ArgFiber(std::uint64_t a0, std::uint64_t a1, std::uint64_t a2, std::uint64_t a3,
              std::uint64_t a4, std::uint64_t a5, std::uint64_t a6, std::uint64_t a7,
              std::uint64_t a8, std::uint64_t a9) {
  g_args[0] = a0;
  g_args[1] = a1;
  g_args[2] = a2;
  g_args[3] = a3;
  g_args[4] = a4;
  g_args[5] = a5;
  g_args[6] = a6;
  g_args[7] = a7;
  g_args[8] = a8;
  g_args[9] = a9;
  g_arg_count = 10;
  SwapContext(g_fiber_context, g_main_context);
}

}  // namespace

int main() {
  // Test 1: ping-pong with the register check, and the signal mask per context.
  {
    FiberStack stack;
    ucontext_t fiber_context{};
    ucontext_t main_context{};
    fiber_context.uc_stack.ss_sp = stack.bytes;
    fiber_context.uc_stack.ss_size = sizeof(stack.bytes);
    fiber_context.uc_stack.ss_flags = 0;
    fiber_context.uc_link = &main_context;
    MakeContext(&fiber_context, reinterpret_cast<void (*)()>(&TestFiber), 0);
#if WOS_FIBER_SWITCH_UNDER_TEST
    Check(fiber_context.uc_mcontext.sp % 16 == 0, "the fiber starts on a 16 byte aligned stack");
    Check((fiber_context.uc_mcontext.sp >= reinterpret_cast<std::uint64_t>(stack.bytes)) &&
              (fiber_context.uc_mcontext.sp <=
               reinterpret_cast<std::uint64_t>(stack.bytes) + sizeof(stack.bytes)),
          "the fiber starts inside its stack");
#endif

    g_fiber_context = &fiber_context;
    g_main_context = &main_context;

    // Main blocks SIGUSR1; the fiber blocks SIGUSR2. Each must see its own mask after switches.
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    sigprocmask(SIG_BLOCK, &mask, nullptr);

    // The first switch starts the fiber: main's state is saved into main_context.
    SwapContext(&main_context, &fiber_context);
    // Each visit switches to main twice (the register check and the loop end), so 100 entries in
    // all let the fiber finish its 50th visit; it then returns to uc_link, which is main.
    for (int i = 1; i <= 99; ++i) {
      sigprocmask(SIG_BLOCK, nullptr, &mask);
      Check(sigismember(&mask, SIGUSR1) == 1, "main keeps SIGUSR1 blocked after a switch");
      Check(sigismember(&mask, SIGUSR2) == 0, "main does not inherit the fiber's SIGUSR2 block");
      if (g_fiber_visits >= 1) {
        // The fiber blocked SIGUSR2 on its first visit: its mask travels with its context.
        Check(g_fiber_has_usr2, "the fiber keeps SIGUSR2 blocked");
        Check(!g_fiber_has_usr1, "the fiber does not inherit main's SIGUSR1 block");
      }
      SwapContext(&main_context, &fiber_context);
    }
    Check(g_fiber_visits == 50, "the fiber ran 50 times");
    Check(g_registers_survived, "callee-saved registers survived every switch");
  }

  // Test 2: returning from the fiber continues in uc_link, which is where main was saved.
  {
    FiberStack stack;
    ucontext_t fiber_context{};
    fiber_context.uc_stack.ss_sp = stack.bytes;
    fiber_context.uc_stack.ss_size = sizeof(stack.bytes);
    fiber_context.uc_link = &g_link_target;
    MakeContext(&fiber_context, reinterpret_cast<void (*)()>(&ReturningFiber), 0);
    const int before = g_returned_fiber_ran;
    SwapContext(&g_link_target, &fiber_context);
    Check(g_returned_fiber_ran == before + 1, "the fiber ran, then returned to uc_link");
  }

  // Test 3: ten arguments, eight in registers and two on the stack.
  {
    FiberStack stack;
    ucontext_t fiber_context{};
    ucontext_t main_context{};
    fiber_context.uc_stack.ss_sp = stack.bytes;
    fiber_context.uc_stack.ss_size = sizeof(stack.bytes);
    fiber_context.uc_link = &main_context;
    MakeContext(&fiber_context, reinterpret_cast<void (*)()>(&ArgFiber), 10, std::uint64_t{11},
                std::uint64_t{22}, std::uint64_t{33}, std::uint64_t{44}, std::uint64_t{55},
                std::uint64_t{66}, std::uint64_t{77}, std::uint64_t{88}, std::uint64_t{99},
                std::uint64_t{1010});
    g_fiber_context = &fiber_context;
    g_main_context = &main_context;
    SwapContext(&main_context, &fiber_context);
    Check(g_arg_count == 10, "the fiber received ten arguments");
    const std::uint64_t expected[] = {11, 22, 33, 44, 55, 66, 77, 88, 99, 1010};
    Check(std::memcmp(g_args, expected, sizeof(expected)) == 0, "the arguments are intact");
  }

  // Test 4: GetContext on the current thread, resumed later, continues after the call.
  {
    // Atomic: the resume lands a second time at the same point, and a value the compiler kept
    // in a callee-saved register would revert to what it was at the first GetContext.
    std::atomic<int> stage{0};
    ucontext_t here{};
    Check(GetContext(&here) == 0, "GetContext returns 0");
    if (stage.load() == 0) {
      stage.store(1);
      // Resume the saved state: the entry stub's SetContext resumes a uc_link the same way.
      ucontext_t dummy{};
      SwapContext(&dummy, &here);
    }
    Check(stage.load() == 1, "the context saved by GetContext resumed after the call");
  }

  // Test 5: a fiber that returns without uc_link exits the process with 0, as glibc's does.
  {
    const pid_t child = fork();
    Check(child >= 0, "fork for the exit test");
    if (child == 0) {
      FiberStack stack;
      ucontext_t fiber_context{};
      ucontext_t main_context{};
      fiber_context.uc_stack.ss_sp = stack.bytes;
      fiber_context.uc_stack.ss_size = sizeof(stack.bytes);
      fiber_context.uc_link = nullptr;
      MakeContext(&fiber_context, reinterpret_cast<void (*)()>(&ReturningFiber), 0);
      SwapContext(&main_context, &fiber_context);
      _exit(kCheckFailed);  // not reached: the entry stub exits
    }
    int status = 0;
    Check(waitpid(child, &status, 0) == child, "waitpid for the exit test");
    Check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "a fiber returning without uc_link exits with 0");
  }

  if (g_failures != 0) {
    std::fprintf(stderr, "%d check(s) failed\n", g_failures);
    return kCheckFailed;
  }
  std::puts("fiber_ucontext_aarch64: all checks passed");
  return 0;
}
