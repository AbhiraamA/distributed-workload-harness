#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <thread>

#include "harness/proxy.h"

using namespace dwh;

namespace {
// As in the harness. Not every system can suppress SIGPIPE per call.
[[maybe_unused]] const auto kIgnoreSigpipe = signal(SIGPIPE, SIG_IGN);

// Echo server for a single connection at a time.
struct Echo {
  int fd, port = 0;
  std::atomic<bool> stop{false};
  std::thread t;
  Echo() {
    fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t n = sizeof a;
    EXPECT_EQ(bind(fd, reinterpret_cast<sockaddr*>(&a), n), 0);
    listen(fd, 8);
    getsockname(fd, reinterpret_cast<sockaddr*>(&a), &n);
    port = ntohs(a.sin_port);
    t = std::thread([this] {
      while (!stop) {
        pollfd p{fd, POLLIN, 0};
        if (poll(&p, 1, 20) <= 0) continue;
        const int c = accept(fd, nullptr, nullptr);
        char b[65536];
        for (ssize_t k; (k = recv(c, b, sizeof b, 0)) > 0;)
          for (ssize_t off = 0; off < k;) {
            const ssize_t w = send(c, b + off, size_t(k - off), 0);
            if (w <= 0) break;
            off += w;
          }
        close(c);
      }
    });
  }
  ~Echo() { stop = true; t.join(); close(fd); }
};
int dial(int port) {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  a.sin_port = htons(uint16_t(port));
  EXPECT_EQ(connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a), 0);
  return fd;
}
bool readable(int fd, int ms) {
  pollfd p{fd, POLLIN, 0};
  return poll(&p, 1, ms) > 0;
}
struct Fixture : ::testing::Test {
  Echo echo;
  ChaosProxy proxy;
  int fd = -1;
  char b[16];
  void SetUp() override {
    const int port = proxy.add_route(echo.port);
    proxy.start();
    fd = dial(port);
  }
  void TearDown() override { close(fd); }
};
}  // namespace

TEST_F(Fixture, PassesLargeDataIntact) {
  std::string out(3'000'000, 0), in;
  Rng r(5);
  for (auto& c : out) c = char(r.next());
  std::thread w([&] {
    for (size_t off = 0; off < out.size();) {
      const ssize_t n = send(fd, out.data() + off, out.size() - off, 0);
      ASSERT_GT(n, 0);
      off += size_t(n);
    }
  });
  std::vector<char> buf(1 << 16);
  while (in.size() < out.size()) {
    const ssize_t n = recv(fd, buf.data(), buf.size(), 0);
    if (n <= 0) break;
    in.append(buf.data(), size_t(n));
  }
  w.join();
  EXPECT_TRUE(in == out);
}
TEST_F(Fixture, AddsLatencyEachWay) {
  proxy.set_latency(0, 40, 0);
  const int64_t t = now_ns();
  send(fd, "x", 1, 0);
  ASSERT_EQ(recv(fd, b, 1, 0), 1);
  const double ms = double(now_ns() - t) / kMs;
  EXPECT_GE(ms, 79);
  EXPECT_LT(ms, 200);
}
TEST_F(Fixture, PartitionHoldsBytesThenDeliversThem) {
  proxy.set_partition(0, true);
  send(fd, "hi", 2, 0);
  EXPECT_FALSE(readable(fd, 150));
  proxy.set_partition(0, false);
  ASSERT_TRUE(readable(fd, 1000));
  EXPECT_EQ(recv(fd, b, sizeof b, 0), 2);
}
TEST_F(Fixture, ResetBreaksTheConnection) {
  send(fd, "x", 1, 0);
  ASSERT_EQ(recv(fd, b, 1, 0), 1);
  proxy.reset_connections(0);
  EXPECT_LE(recv(fd, b, 1, 0), 0);
}

// A listener with a full backlog drops SYNs, so connecting to it hangs, as it
// does for a dead container. Other routes must not notice. The backlog is 1
// because macOS reads 0 as "use the default", which is 128.
TEST(Proxy, HangingUpstreamDoesNotStallOtherRoutes) {
  Echo echo;
  const int stuck = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t n = sizeof a;
  ASSERT_EQ(bind(stuck, reinterpret_cast<sockaddr*>(&a), n), 0);
  listen(stuck, 1);
  getsockname(stuck, reinterpret_cast<sockaddr*>(&a), &n);
  std::vector<int> fill;
  for (int i = 0; i < 4; ++i) {
    fill.push_back(platform::tcp_socket());
    (void)!connect(fill.back(), reinterpret_cast<sockaddr*>(&a), n);
  }
  pollfd last{fill.back(), POLLOUT, 0};
  ASSERT_EQ(poll(&last, 1, 100), 0) << "connecting to the full listener did not hang";
  ChaosProxy proxy;
  const int good = proxy.add_route(echo.port), bad = proxy.add_route(ntohs(a.sin_port));
  proxy.start();
  const int fd = dial(good), hung = dial(bad);
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  send(fd, "x", 1, 0);
  EXPECT_TRUE(readable(fd, 500));
  for (int f : fill) close(f);
  close(fd);
  close(hung);
  close(stuck);
}
