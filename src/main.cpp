// The host entry point.
//
// Windows and Linux: REX_TITLE_APP_MAIN defines wWinMain / main and hands the steps to RunApp,
// which calls them in the order the SDK documents.
//
// Android: SDL's Java activity loads libmain.so and calls SDL_main on the thread it creates.
// SDL_main.h only declares SDL_main there (SDL_MAIN_NEEDED), so the entry is spelled out: the
// startup self-test runs first (startup_selftest.cpp), then exactly what REX_TITLE_APP_MAIN does,
// the arguments parsed by the SDK and handed to RunApp. RunApp first calls the two
// AndroidInitialize functions the SDK exports (rex::memory: ASharedMemory from libandroid.so;
// rex::platform: pthread_getname_np from libc.so), which its memory and thread code use from
// API 26. The window comes from SDL; SDK patch 0003 hands its ANativeWindow to the Vulkan
// presenter.

#include <rex/app/app.h>
#include <rex/app/title_app.h>
#include <rex/cli.h>
#include <rex/memory/virtual_memory.h>
#include <rex/platform/thread.h>
#include <rex/result.h>
#include "generated/wos/wos_init.h"
#include "startup_selftest.h"
#include "wos/boot_clock.h"
#include "wos/port.h"
#if defined(__ANDROID__)
#include <SDL3/SDL_main.h>
#include <android/log.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <ucontext.h>
#include <unistd.h>
#include <unwind.h>
#endif

namespace {

class WoSApp final : public rex::app::TitleApp {
 public:
  WoSApp() : TitleApp(WOS_GAME_TITLE, kPPCImageConfig) {}

 protected:
  [[nodiscard]] rex::AppSysRequirements GetRequirements() const override {
    rex::AppSysRequirements req = TitleApp::GetRequirements();
    if (port_.UseNativeRenderer()) {
      req.graphics_family = rex::GraphicsFamily::kNone;
    }
    return req;
  }
  [[nodiscard]] rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    return port_.Configure(settings);
  }
  std::span<const rex::CLIAction> GetActions() const override { return port_.Actions(); }
  [[nodiscard]] rex::Result<void> OnAction(const rex::CLIActionHit& hit) override {
    return port_.Action(hit);
  }
  void OnRegisterModules(std::vector<rex::IModule*>& modules) override {
    port_.RegisterModules(modules);
  }
  [[nodiscard]] rex::Result<void> OnInit() override {
    rex::ui::IUISystem* ui = FindUI();
    return ui ? port_.Init(*ui, port_.UseNativeRenderer() ? nullptr : &GetGraphics()) : rex::Ok();
  }
  [[nodiscard]] rex::Result<void> OnTitleLaunch(rex::kernel::TitleRuntime& title) override {
    return port_.TitleLaunch(title);
  }
  void OnShutdown() override { port_.Shutdown(); }

 private:
  wos::Port port_;
};

int RunApp(WoSApp& app, const rex::CLIArgList& args) {
#if defined(__ANDROID__)
  rex::memory::AndroidInitialize();
  rex::platform::AndroidInitialize();
#endif
  int exit_code = 1;
  wos::boot::Mark("platform hooks installed");
  const bool initialised = app.Init(args).has_value();
  wos::boot::Mark(initialised ? "app initialised (settings, window, device)"
                             : "app initialisation failed");
  if (initialised && app.LaunchTitle()) {
    wos::boot::Mark("title launched (guest modules ready)");
    app.Run();
  }
  exit_code = app.Shutdown();
#if defined(__ANDROID__)
  rex::platform::AndroidShutdown();
  rex::memory::AndroidShutdown();
#endif
  return exit_code;
}

}  // namespace

#if defined(__ANDROID__)
namespace {

struct CrashBacktraceState {
  int fd = -1;
  int depth = 0;
  static constexpr int kMaxDepth = 24;
};

void WriteStr(int fd, const char* s) noexcept {
  if (fd < 0 || !s) return;
  size_t len = 0;
  while (s[len]) ++len;
  (void)::write(fd, s, len);
}

void WriteHex(int fd, uintptr_t v) noexcept {
  char buf[2 + sizeof(uintptr_t) * 2];
  buf[0] = '0';
  buf[1] = 'x';
  static constexpr char kHex[] = "0123456789abcdef";
  for (size_t i = 0; i < sizeof(uintptr_t) * 2; ++i) {
    const unsigned shift = static_cast<unsigned>((sizeof(uintptr_t) * 2 - 1 - i) * 4);
    buf[2 + i] = kHex[(v >> shift) & 0xFu];
  }
  (void)::write(fd, buf, sizeof(buf));
}

_Unwind_Reason_Code CrashUnwindCallback(struct _Unwind_Context* ctx, void* arg) noexcept {
  auto* st = static_cast<CrashBacktraceState*>(arg);
  if (st->depth >= CrashBacktraceState::kMaxDepth) return _URC_END_OF_STACK;
  const uintptr_t pc = _Unwind_GetIP(ctx);
  if (!pc) return _URC_END_OF_STACK;
  Dl_info info{};
  const bool has_info = (dladdr(reinterpret_cast<void*>(pc), &info) != 0);
  WriteStr(st->fd, "  #");
  char idx[3] = {static_cast<char>('0' + (st->depth / 10)),
                 static_cast<char>('0' + (st->depth % 10)), ' '};
  (void)::write(st->fd, idx, 3);
  WriteHex(st->fd, pc);
  if (has_info && info.dli_fname) {
    WriteStr(st->fd, " ");
    WriteStr(st->fd, info.dli_fname);
    if (info.dli_sname) {
      WriteStr(st->fd, " (");
      WriteStr(st->fd, info.dli_sname);
      WriteStr(st->fd, "+");
      WriteHex(st->fd, pc - reinterpret_cast<uintptr_t>(info.dli_saddr));
      WriteStr(st->fd, ")");
    } else if (info.dli_fbase) {
      WriteStr(st->fd, " (+");
      WriteHex(st->fd, pc - reinterpret_cast<uintptr_t>(info.dli_fbase));
      WriteStr(st->fd, ")");
    }
  }
  WriteStr(st->fd, "\n");
  ++st->depth;
  return _URC_NO_REASON;
}

struct sigaction g_prev_sa[4]{};
constexpr int kCrashSignals[4] = {SIGSEGV, SIGABRT, SIGBUS, SIGFPE};
const char* CrashSignalName(int sig) noexcept {
  switch (sig) {
    case SIGSEGV: return "SIGSEGV";
    case SIGABRT: return "SIGABRT";
    case SIGBUS:  return "SIGBUS";
    case SIGFPE:  return "SIGFPE";
    default:      return "SIGNAL";
  }
}

extern "C" __attribute__((weak)) const char* plume_last_vk_op() noexcept;
extern "C" __attribute__((weak)) int plume_last_vk_in_call() noexcept;

void WriteDec(int fd, int64_t v) noexcept {
  char buf[24];
  size_t len = 0;
  uint64_t uv = 0;
  if (v < 0) {
    buf[len++] = '-';
    uv = static_cast<uint64_t>(-(v + 1)) + 1;
  } else {
    uv = static_cast<uint64_t>(v);
  }
  char tmp[22];
  size_t n = 0;
  do {
    tmp[n++] = static_cast<char>('0' + (uv % 10));
    uv /= 10;
  } while (uv != 0);
  while (n > 0) buf[len++] = tmp[--n];
  (void)::write(fd, buf, len);
}

void CrashSignalHandler(int sig, siginfo_t* info, void* uctx_raw) noexcept {
  static volatile sig_atomic_t in_handler = 0;
  if (in_handler) _exit(128 + sig);
  in_handler = 1;

  char thread_name[32]{};
  prctl(PR_GET_NAME, thread_name, 0, 0, 0);
  const uintptr_t fault = info ? reinterpret_cast<uintptr_t>(info->si_addr) : 0;
  const int si_code = info ? info->si_code : 0;
  const char* vk_op = (plume_last_vk_op != nullptr) ? plume_last_vk_op() : "unavailable";
  const int vk_in_call = (plume_last_vk_in_call != nullptr) ? plume_last_vk_in_call() : -1;
  uintptr_t pc = 0, lr = 0, sp = 0, pstate = 0;
#if defined(__aarch64__)
  const ucontext_t* uctx = static_cast<const ucontext_t*>(uctx_raw);
  if (uctx != nullptr) {
    pc = static_cast<uintptr_t>(uctx->uc_mcontext.pc);
    lr = static_cast<uintptr_t>(uctx->uc_mcontext.regs[30]);
    sp = static_cast<uintptr_t>(uctx->uc_mcontext.sp);
    pstate = static_cast<uintptr_t>(uctx->uc_mcontext.pstate);
  }
#else
  (void)uctx_raw;
#endif

  __android_log_print(ANDROID_LOG_FATAL, "WoSCrash",
                      "FATAL %s (%d) si_code=%d thread=%s fault=0x%lx pc=0x%lx lr=0x%lx sp=0x%lx vk=%s in_call=%d",
                      CrashSignalName(sig), sig, si_code, thread_name,
                      static_cast<unsigned long>(fault),
                      static_cast<unsigned long>(pc),
                      static_cast<unsigned long>(lr),
                      static_cast<unsigned long>(sp),
                      vk_op ? vk_op : "null", vk_in_call);

  const int fd = ::open("/storage/emulated/0/WOB/LOGS/crash_last.log",
                        O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd >= 0) {
    WriteStr(fd, "=== WoS NATIVE CRASH ===\nsignal: ");
    WriteStr(fd, CrashSignalName(sig));
    WriteStr(fd, "\nsi_code: ");
    WriteDec(fd, si_code);
    WriteStr(fd, "\nthread: ");
    WriteStr(fd, thread_name);
    WriteStr(fd, "\nfault_addr: ");
    WriteHex(fd, fault);
    WriteStr(fd, "\npc: ");
    WriteHex(fd, pc);
    WriteStr(fd, "\nlr: ");
    WriteHex(fd, lr);
    WriteStr(fd, "\nsp: ");
    WriteHex(fd, sp);
    WriteStr(fd, "\npstate: ");
    WriteHex(fd, pstate);
    WriteStr(fd, "\nvk_last_op: ");
    WriteStr(fd, vk_op ? vk_op : "null");
    WriteStr(fd, "\nvk_in_call: ");
    WriteDec(fd, vk_in_call);
#if defined(__aarch64__)
    if (uctx != nullptr) {
      WriteStr(fd, "\nregisters:\n");
      for (int i = 0; i < 31; ++i) {
        if ((i & 3) == 0) WriteStr(fd, "  ");
        WriteStr(fd, "x");
        if (i < 10) WriteStr(fd, "0");
        WriteDec(fd, i);
        WriteStr(fd, "=");
        WriteHex(fd, static_cast<uintptr_t>(uctx->uc_mcontext.regs[i]));
        WriteStr(fd, ((i & 3) == 3 || i == 30) ? "\n" : " ");
      }
    }
#endif
    WriteStr(fd, "\nbacktrace:\n");
    CrashBacktraceState st{fd, 0};
    _Unwind_Backtrace(CrashUnwindCallback, &st);
    ::fsync(fd);
    ::close(fd);
  }

  for (size_t i = 0; i < 4; ++i) {
    if (kCrashSignals[i] == sig) {
      ::sigaction(sig, &g_prev_sa[i], nullptr);
      break;
    }
  }
  ::raise(sig);
}

void InstallCrashSignalHandler() noexcept {
  alignas(16) static unsigned char alt_stack[64 * 1024];
  stack_t ss{};
  ss.ss_sp = alt_stack;
  ss.ss_size = sizeof(alt_stack);
  (void)::sigaltstack(&ss, nullptr);
  struct sigaction sa{};
  sa.sa_sigaction = CrashSignalHandler;
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
  sigemptyset(&sa.sa_mask);
  for (size_t i = 0; i < 4; ++i) {
    (void)::sigaction(kCrashSignals[i], &sa, &g_prev_sa[i]);
  }
}

}  // namespace

extern "C" __attribute__((visibility("default"))) int SDL_main(int argc, char** argv) {
  InstallCrashSignalHandler();
  wos::boot::Mark("SDL_main entered");
  wos::LogStartupSelfTest(argc, argv);
  wos::boot::Mark("startup self-test done");
  return ::rex::app::detail::RunGuarded([&] {
    const rex::CLIArgList args = rex::CLIArgList::Parse(argc, argv);
    wos::boot::Mark("command line parsed");
    WoSApp app;
    return RunApp(app, args);
  });
}
#else
REX_TITLE_APP_MAIN(WoSApp, RunApp)
#endif
