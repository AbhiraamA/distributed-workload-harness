#include <arpa/inet.h>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>

#include "common/util.h"
#include "platform/platform.h"

using namespace dwh;

namespace {

constexpr int64_t kMiB = 1024 * 1024;

// tests/child.cpp, started the way the harness starts a worker.
struct Child {
  std::string log;
  pid_t pid;
  size_t seen = 0;
  explicit Child(const std::string& mode)
      : log(::testing::TempDir() + "dwh_child_" + mode + "_" + std::to_string(getpid())) {
    std::filesystem::remove(log);
    pid = platform::spawn({TEST_CHILD, mode}, log);
  }
  ~Child() {
    if (pid > 0) finish();
    std::filesystem::remove(log);
  }
  // The next line the child prints, or "" after five seconds.
  std::string line() {
    for (int i = 0; i < 1000; ++i) {
      std::ifstream f(log);
      std::string s;
      for (size_t k = 0; k <= seen && std::getline(f, s); ++k)
        if (k == seen && !f.eof()) return ++seen, s;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return "";
  }
  void next() { kill(pid, SIGUSR1); }
  rusage finish() {
    rusage r{};
    kill(pid, SIGKILL);
    wait4(pid, nullptr, 0, &r);
    pid = -1;
    return r;
  }
};

struct TcpPair {
  int client = -1, server = -1;
  TcpPair() {
    const int l = platform::tcp_socket();
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t n = sizeof a;
    EXPECT_EQ(bind(l, reinterpret_cast<sockaddr*>(&a), n), 0);
    EXPECT_EQ(listen(l, 1), 0);
    getsockname(l, reinterpret_cast<sockaddr*>(&a), &n);
    client = platform::tcp_socket();
    (void)!connect(client, reinterpret_cast<sockaddr*>(&a), n);
    pollfd p{l, POLLIN, 0};
    EXPECT_EQ(poll(&p, 1, 1000), 1);
    server = platform::accept_socket(l);
    EXPECT_GE(server, 0);
    close(l);
  }
  ~TcpPair() {
    if (client >= 0) close(client);
    if (server >= 0) close(server);
  }
  void close_client() { close(client), client = -1; }
};

bool close_on_exec(int fd) { return fcntl(fd, F_GETFD) & FD_CLOEXEC; }
bool non_blocking(int fd) { return fcntl(fd, F_GETFL) & O_NONBLOCK; }

template <class Wait>
double median_lateness_ms(double timeout_ms, Wait wait) {
  std::vector<double> late;
  for (int i = 0; i < 51; ++i) {
    const int64_t t = now_ns();
    wait(int64_t(timeout_ms * kMs));
    late.push_back(double(now_ns() - t) / kMs - timeout_ms);
    EXPECT_GE(late.back(), -0.05 * timeout_ms);
  }
  std::sort(late.begin(), late.end());
  return late[late.size() / 2];
}

// How late the kernel itself wakes a sleeper. Virtual machines can add more than
// a millisecond, which no way of waiting can avoid. On macOS a plain sleep is
// subject to timer coalescing, which the poller must do better than.
double kernel_lateness_ms([[maybe_unused]] double timeout_ms) {
#ifdef __linux__
  return median_lateness_ms(timeout_ms, [](int64_t ns) {
    const timespec ts{0, ns};
    clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, nullptr);
  });
#else
  return 0;
#endif
}

}  // namespace

// The memory cap and the leak gate both rest on this: a reading that never came
// down would hide the cap and could not tell a leak from a peak.
TEST(Platform, MemoryRisesWithUseAndFallsWhenFreed) {
  Child c("memory");
  ASSERT_EQ(c.line(), "ready");
  const int64_t before = platform::memory_bytes(c.pid);
  ASSERT_GT(before, 0);
  for (int i = 0; i < 3; ++i) {
    c.next();
    ASSERT_EQ(c.line(), "allocated");
    const int64_t used = platform::memory_bytes(c.pid) - before;
    EXPECT_GT(used, 60 * kMiB);
    EXPECT_LT(used, 72 * kMiB);
    c.next();
    ASSERT_EQ(c.line(), "freed");
    EXPECT_LT(platform::memory_bytes(c.pid) - before, 4 * kMiB);
  }
}

// wait4() reports CPU time in fixed units, so it exposes a wrong conversion.
TEST(Platform, CpuTimeAgreesWithTheKernelsFinalAccount) {
  Child c("cpu");
  ASSERT_EQ(c.line(), "burned");
  const double live = platform::cpu_seconds(c.pid);
  const rusage r = c.finish();
  const double final_account = double(r.ru_utime.tv_sec + r.ru_stime.tv_sec) +
                               double(r.ru_utime.tv_usec + r.ru_stime.tv_usec) / 1e6;
  EXPECT_GE(live, 0.45);
  EXPECT_NEAR(live, final_account, 0.05);
}

TEST(Platform, ReadingsOfAMissingProcessFail) {
  Child c("cpu");
  const pid_t pid = c.pid;
  c.finish();
  EXPECT_EQ(platform::memory_bytes(pid), -1);
  EXPECT_EQ(platform::cpu_seconds(pid), -1);
}

TEST(Platform, ChildInheritsNoOtherDescriptors) {
  // Deliberately without close-on-exec, like a descriptor opened by a library.
  const int file = open("/dev/null", O_RDONLY), sock = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GT(file, 2);
  ASSERT_FALSE(close_on_exec(file));
  const int high = fcntl(sock, F_DUPFD, 200);
  ASSERT_GE(high, 200);
  Child c("descriptors");
  EXPECT_EQ(c.line(), "open: 0 1 2");
  for (int fd : {file, sock, high}) close(fd);
}

TEST(Platform, SpawnReportsAMissingProgram) {
  EXPECT_THROW(platform::spawn({"/nonexistent/worker"}, "/dev/null"), std::runtime_error);
}

TEST(Platform, DescriptorsAreCloseOnExec) {
  int p[2];
  ASSERT_TRUE(platform::make_pipe(p));
  TcpPair t;
  platform::Waker w;
  for (int fd : {p[0], p[1], t.client, t.server, w.fd()}) EXPECT_TRUE(close_on_exec(fd));
  for (int fd : {t.client, t.server, w.fd()}) EXPECT_TRUE(non_blocking(fd));
  close(p[0]);
  close(p[1]);
}

TEST(Platform, PollerHasSubMillisecondTimeouts) {
  platform::Waker w;
  platform::Poller p;
  std::vector<pollfd> fds = {{w.fd(), POLLIN, 0}};
  auto wait = [&](int64_t ns) { EXPECT_EQ(p.wait(fds, ns), 0); };
  EXPECT_LT(median_lateness_ms(0.3, wait), 0.6);  // poll() would round up to 1 ms
  EXPECT_LT(median_lateness_ms(5, wait), kernel_lateness_ms(5) + 1);
}

TEST(Platform, PunctualThreadWakesOnTime) {
  std::mutex m;
  std::condition_variable cv;
  auto wait = [&](int64_t ns) {
    std::unique_lock l(m);
    cv.wait_until(l, to_steady(now_ns() + ns), [] { return false; });
  };
  const platform::PunctualThread punctual;
  EXPECT_LT(median_lateness_ms(20, wait), kernel_lateness_ms(20) + 1);
}

TEST(Platform, WakerInterruptsAWaitAndIsCleared) {
  platform::Waker w;
  platform::Poller p;
  std::vector<pollfd> fds = {{w.fd(), POLLIN, 0}};
  std::thread t([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    w.wake();
  });
  EXPECT_EQ(p.wait(fds, 5000 * kMs), 1);
  EXPECT_TRUE(fds[0].revents & POLLIN);
  t.join();
  // More wake-ups than a pipe can hold must neither block nor outlast one clear.
  for (int i = 0; i < 100'000; ++i) w.wake();
  while (p.wait(fds, 0) > 0) w.clear();
  EXPECT_EQ(p.wait(fds, 2 * kMs), 0);
}

TEST(Platform, AnUnusedTimeoutDoesNotEndTheNextWait) {
  platform::Waker w;
  platform::Poller p;
  std::vector<pollfd> fds = {{w.fd(), POLLIN, 0}};
  w.wake();
  EXPECT_EQ(p.wait(fds, 5 * kMs), 1);  // returns at once, before the timeout
  w.clear();
  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  const int64_t t = now_ns();
  EXPECT_EQ(p.wait(fds, 50 * kMs), 0);
  EXPECT_GE(now_ns() - t, 49 * kMs);
}

TEST(Platform, PeerCloseIsSeenWithAndWithoutUnreadData) {
  for (const bool unread : {false, true})
    for (const bool during_wait : {false, true}) {
      TcpPair t;
      platform::Poller p;
      if (unread) {
        pollfd in{t.server, POLLIN, 0};
        ASSERT_EQ(platform::send_bytes(t.client, "hello", 5), 5);
        ASSERT_EQ(poll(&in, 1, 1000), 1);
      }
      std::vector<pollfd> fds = {{t.server, platform::kPeerClosed, 0}};
      EXPECT_EQ(p.wait(fds, 50 * kMs), 0) << "unread data must not look like a hang-up";
      std::thread closer([&] {
        if (during_wait) std::this_thread::sleep_for(std::chrono::milliseconds(30));
        t.close_client();
      });
      if (!during_wait) closer.join();
      const int64_t start = now_ns();
      EXPECT_EQ(p.wait(fds, 1000 * kMs), 1) << "unread=" << unread << " during=" << during_wait;
      EXPECT_TRUE(fds[0].revents);
      EXPECT_LT(now_ns() - start, 500 * kMs);
      if (during_wait) closer.join();
    }
}

TEST(Platform, SendingToAClosedPeerRaisesNoSignal) {
  const auto old = signal(SIGPIPE, SIG_DFL);
  TcpPair t;
  t.close_client();
  ssize_t n = 0;
  for (int i = 0; i < 100 && n >= 0; ++i) {
    n = platform::send_bytes(t.server, "x", 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_EQ(n, -1);
  signal(SIGPIPE, old);
}
