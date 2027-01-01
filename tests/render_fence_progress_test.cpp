// Regression guard for the wall-crawl freeze:
// The guest waits on D3D fences mid-frame (wos_rt_wait -> RenderThreadWait). The render
// worker previously published q.executed only for Present commands, so a fence covering
// draws issued after the last Present blocked the guest forever while the worker sat idle:
// gameplay froze with audio/touch still alive. Every executed command must advance executed.

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

#ifndef WOS_SOURCE_DIR
#define WOS_SOURCE_DIR "."
#endif

namespace {
int g_failures = 0;

std::string ReadFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    std::fprintf(stderr, "FAIL: cannot read %s\n", path.c_str());
    ++g_failures;
    return {};
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void Check(bool ok, const char* what) {
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}
}  // namespace

int main() {
  const std::string src = ReadFile(
      WOS_SOURCE_DIR "/src/gpu/native/renderer/src/gpu/render_thread.cpp");

  const size_t present_case = src.find("case RenderCommandType::Present:");
  Check(present_case != std::string::npos, "Present command case exists");
  if (present_case != std::string::npos) {
    const size_t end = src.find("case RenderCommandType::Unlock:", present_case);
    const std::string body = src.substr(present_case, end - present_case);
    Check(body.find("PublishExecuted") == std::string::npos,
          "Present no longer owns the only executed-sequence publish");
  }

  // The sequential batch loop must publish executed after each executed command.
  const size_t exec_call = src.find("Execute(s, q, c);", src.find("void WorkerMain()"));
  Check(exec_call != std::string::npos, "WorkerMain executes queued commands");
  if (exec_call != std::string::npos) {
    const std::string after = src.substr(exec_call, 700);
    Check(after.find("PublishExecuted(q, c.seq);") != std::string::npos,
          "WorkerMain publishes executed for every sequential command");
  }

  // Sorted draw runs must publish the last logical sequence once the whole run finished.
  Check(src.find("PublishExecuted(q, q.slots[(head + run - 1) & kQueueMask].seq);") !=
            std::string::npos,
        "sorted draw run advances executed after completing the run");

  if (g_failures) {
    std::fprintf(stderr, "%d render fence progress check(s) failed\n", g_failures);
    return 1;
  }
  std::printf("render_fence_progress_test: ok\n");
  return 0;
}
