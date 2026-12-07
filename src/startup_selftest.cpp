#include "startup_selftest.h"

// The game process died on the phone inside rex::CLIArgList::Parse before anything was logged, at
// the point where the local argument vector releases its buffer: scudo was asked to free a pointer
// that no allocator in the process could have produced (see PORT_PROGRESS.md, WOS-VER-04). Nothing
// in the dump says where that pointer came from, so the first thing the entry point does on Android
// is write down what the process's allocation entry points resolve to and run the same allocation
// pattern through each of them, to logcat and to a file the launcher's log snapshot survives.

#if defined(__ANDROID__)

#include <android/log.h>
#include <dlfcn.h>
#include <sys/prctl.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>
#include <span>
#include <string>
#include <vector>

#include <rex/cli.h>
#include <rex/memory/host.h>

namespace wos {
namespace {

constexpr const char* kLogTag = "WoS";
constexpr const char* kRootPrefix = "--wos-host-root=";
constexpr size_t kRootPrefixLength = 16;
constexpr unsigned kRexMagic = 0xA110C8EDu;  // rex::memory's block header, host_alloc.cpp

// logcat, plus <host root>/LOGS/startup.log when the arguments name a host root. Every line is
// flushed as it is written; the file exists to be read after a crash.
class Log {
 public:
  explicit Log(int argc, char* argv[]) noexcept {
    for (int i = 1; i < argc && argv[i] != nullptr; ++i) {
      if (std::strncmp(argv[i], kRootPrefix, kRootPrefixLength) == 0) {
        const int written = std::snprintf(path_, sizeof path_, "%s/LOGS/startup.log", argv[i] + kRootPrefixLength);
        if (written > 0 && static_cast<size_t>(written) < sizeof path_) {
          file_ = std::fopen(path_, "a");
        }
      }
    }
  }
  ~Log() {
    if (file_ != nullptr) {
      std::fclose(file_);
    }
  }
  Log(const Log&) = delete;
  Log& operator=(const Log&) = delete;

  void operator()(const char* format, ...) const noexcept {
    char line[768];
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof line, format, args);
    va_end(args);
    __android_log_print(ANDROID_LOG_INFO, kLogTag, "%s", line);
    if (file_ != nullptr) {
      std::fputs(line, file_);
      std::fputc('\n', file_);
      std::fflush(file_);
    }
  }

 private:
  char path_[512] = {};
  std::FILE* file_ = nullptr;  // written through a const Log: the sink, not the log's state
};

struct Where {
  const char* object = "?";
  const char* symbol = "?";
};

Where WhereIs(const void* address) noexcept {
  if (address == nullptr) {
    return {};
  }
  Dl_info info = {};
  if (dladdr(const_cast<void*>(address), &info) == 0) {
    return {};
  }
  const char* object = info.dli_fname != nullptr ? info.dli_fname : "?";
  const char* slash = std::strrchr(object, '/');
  return {slash != nullptr ? slash + 1 : object, info.dli_sname != nullptr ? info.dli_sname : "?"};
}

void LogAddress(const Log& log, const char* what, const void* address) noexcept {
  const Where where = WhereIs(address);
  log("  %-44s %p  %s %s", what, address, where.object, where.symbol);
}

// The 16 bytes in front of a block say which allocator made it: a rex block starts with the magic
// word and records its base offset, anything else is a plain malloc block (scudo's chunk header).
void LogBlock(const Log& log, const char* what, const void* pointer) noexcept {
  if (pointer == nullptr) {
    log("  %-44s null", what);
    return;
  }
  const auto* bytes = static_cast<const unsigned char*>(pointer) - 16;
  unsigned magic = 0;
  unsigned offset = 0;
  std::memcpy(&magic, bytes, sizeof magic);
  std::memcpy(&offset, bytes + 4, sizeof offset);
  log("  %-44s %p  [%02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x] %s", what, pointer,
      bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7], bytes[8], bytes[9],
      bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15],
      magic == kRexMagic ? "rex block header" : "no rex header: plain malloc block");
  if (magic == kRexMagic) {
    log("  %-44s base offset %u", "", offset);
  }
}

void LogExported(const Log& log, const char* symbol) noexcept {
  void* address = dlsym(RTLD_DEFAULT, symbol);
  if (address == nullptr) {
    log("  dlsym RTLD_DEFAULT %-52s  not found (hidden or absent)", symbol);
    return;
  }
  LogAddress(log, symbol, address);
}

template <typename Fn>
void LogBound(const Log& log, const char* what, Fn function) noexcept {
  LogAddress(log, what, reinterpret_cast<const void*>(function));
}

void LogEntryPoints(Log& log) noexcept {
  log("exported symbols, first in the lookup order of this DSO:");
  LogExported(log, "_Znwm");                    // operator new(size_t)
  LogExported(log, "_ZdlPv");                   // operator delete(void*)
  LogExported(log, "_ZdlPvm");                  // operator delete(void*, size_t)
  LogExported(log, "_ZnwmRKSt9nothrow_t");      // operator new(size_t, nothrow)
  LogExported(log, "malloc");
  LogExported(log, "free");
  LogExported(log, "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6__initEPKcm");  // string(const char*)
  LogExported(log, "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEED1Ev");          // ~string()
  LogExported(log, "__cxa_throw");
  log("what the code in this DSO is bound to:");
  LogBound(log, "operator new(size_t)", static_cast<void* (*)(size_t)>(&::operator new));
  LogBound(log, "operator delete(void*, size_t)", static_cast<void (*)(void*, size_t)>(&::operator delete));
  LogBound(log, "rex::memory::NewBlock", static_cast<void* (*)(size_t, size_t, rex::memory::detail::AllocType, bool)>(
                                                &rex::memory::detail::NewBlock));
  LogBound(log, "rex::memory::DeleteBlock",
           static_cast<void (*)(void*, size_t, rex::memory::detail::AllocType)>(&rex::memory::detail::DeleteBlock));
  LogBound(log, "rex::CLIArgList::Parse(int, char**)",
           static_cast<rex::CLIArgList (*)(int, char**)>(&rex::CLIArgList::Parse));
  LogBound(log, "rex::CLIArgList::Parse(span<const string>)",
           static_cast<rex::CLIArgList (*)(std::span<const std::string>)>(&rex::CLIArgList::Parse));
}

void RunProbes(Log& log, int argc, char* argv[]) noexcept {
  log("probes (each one logs the block it made before releasing it):");
  {
    log("  malloc/free 64");
    void* block = std::malloc(64);
    LogBlock(log, "malloc(64)", block);
    std::free(block);
  }
  {
    log("  operator new/delete 64 through this DSO's allocator");
    void* block = ::operator new(64);
    LogBlock(log, "::operator new(64)", block);
    ::operator delete(block);
  }
  {
    log("  rex::memory::NewBlock/DeleteBlock 64");
    void* block = rex::memory::detail::NewBlock(64, 0, rex::memory::detail::AllocType::kRaw, false);
    LogBlock(log, "rex::memory::NewBlock(64)", block);
    rex::memory::detail::DeleteBlock(block, 0, rex::memory::detail::AllocType::kRaw);
  }
  {
    log("  std::string of 64 chars, made and destroyed by libc++");
    std::string text(64, 'x');
    LogBlock(log, "std::string(64, 'x') data", text.c_str());
  }
  {
    log("  std::vector<std::string> of the arguments, then CLIArgList::Parse(span)");
    std::vector<std::string> args;
    for (int i = 1; i < argc && argv[i] != nullptr; ++i) {
      args.emplace_back(static_cast<const char*>(argv[i]));
    }
    LogBlock(log, "vector buffer", args.data());
    log("  %-44s %zu of %zu", "size, capacity", args.size(), args.capacity());
    for (size_t i = 0; i < args.size(); ++i) {
      const std::string& value = args[i];
      log("  [%zu] %s", i, value.c_str());
      if (value.size() > 22) {
        LogBlock(log, "  long string data", value.c_str());
      }
    }
    const std::span<const std::string> view(args.data(), args.size());
    const rex::CLIArgList parsed = rex::CLIArgList::Parse(view);
    const auto root = parsed.Get("wos-host-root");
    const auto game = parsed.Get("wos-host-game");
    log("  %-44s %zu options, root %s, game %s", "CLIArgList::Parse(span)", parsed.GetOptions().size(),
        root.has_value() ? std::string(*root).c_str() : "(none)",
        game.has_value() ? std::string(*game).c_str() : "(none)");
  }
  log("probes complete");
}

}  // namespace

void LogStartupSelfTest(int argc, char* argv[]) noexcept {
  Log log(argc, argv);
  log("startup self-test: pid %d, %zu-byte pointers, %s", static_cast<int>(getpid()), sizeof(void*),
#ifdef NDEBUG
      "NDEBUG");
#else
      "assertions on");
#endif
#ifdef PR_GET_TAGGED_ADDR_CTRL
  log("tagged address control: 0x%lx", prctl(PR_GET_TAGGED_ADDR_CTRL, 0, 0, 0, 0));
#endif
  for (int i = 0; i < argc && argv[i] != nullptr; ++i) {
    log("  argv[%d] = %s", i, argv[i]);
  }
  LogEntryPoints(log);
  RunProbes(log, argc, argv);
  log("startup self-test done");
}

}  // namespace wos

#else  // !__ANDROID__

namespace wos {

void LogStartupSelfTest(int argc, char* argv[]) noexcept {
  (void)argc;
  (void)argv;
}

}  // namespace wos

#endif  // __ANDROID__
