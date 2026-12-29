// A process for test_platform.cpp to observe. It prints one line per step and
// waits for SIGUSR1 before the next.
#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>

#include <cstdio>
#include <cstdlib>
#include <string>

namespace {
sigset_t g_next;

void step(const std::string& line) {
  std::puts(line.c_str());
  std::fflush(stdout);
  int sig = 0;
  sigwait(&g_next, &sig);
}

double cpu_used() {
  rusage r{};
  getrusage(RUSAGE_SELF, &r);
  return double(r.ru_utime.tv_sec + r.ru_stime.tv_sec) +
         double(r.ru_utime.tv_usec + r.ru_stime.tv_usec) / 1e6;
}
}  // namespace

int main(int argc, char** argv) {
  sigemptyset(&g_next);
  sigaddset(&g_next, SIGUSR1);
  sigprocmask(SIG_BLOCK, &g_next, nullptr);
  const std::string mode = argc > 1 ? argv[1] : "";
  if (mode == "memory") {
    constexpr size_t kSize = 64 << 20;
    step("ready");
    for (int i = 0; i < 3; ++i) {
      auto* block = static_cast<volatile char*>(std::malloc(kSize));
      if (!block) return 1;
      for (size_t k = 0; k < kSize; k += 1024) block[k] = 1;
      step("allocated");
      std::free(const_cast<char*>(block));
      step("freed");
    }
  } else if (mode == "cpu") {
    volatile unsigned long n = 0;
    while (cpu_used() < 0.5) n = n + 1;
    step("burned");
  } else if (mode == "descriptors") {
    std::string open = "open:";
    for (int fd = 0; fd < 1024; ++fd)
      if (fcntl(fd, F_GETFD) >= 0) open += " " + std::to_string(fd);
    step(open);
  } else {
    return 64;
  }
  return 0;
}
