#include "harness/proxy.h"

#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <stdexcept>

namespace dwh {
namespace {

constexpr size_t kMaxQueued = 8 << 20;

sockaddr_in loopback(int port) {
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  a.sin_port = htons(static_cast<uint16_t>(port));
  return a;
}

int listener(int& port) {
  const int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  sockaddr_in a = loopback(0);
  socklen_t len = sizeof a;
  if (fd < 0 || bind(fd, reinterpret_cast<sockaddr*>(&a), len) || listen(fd, 64) ||
      getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len))
    throw std::runtime_error("proxy: cannot listen");
  port = ntohs(a.sin_port);
  return fd;
}

void no_delay(int fd) {
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
}

}  // namespace

int free_port() {
  int port = 0;
  close(listener(port));
  return port;
}

ChaosProxy::ChaosProxy() : wake_fd_(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) {
  if (wake_fd_ < 0) throw std::runtime_error("proxy: eventfd failed");
}

ChaosProxy::~ChaosProxy() {
  stop_ = true;
  wake();
  if (thread_.joinable()) thread_.join();
  for (auto& c : conns_) close(c.client), close(c.upstream);
  for (auto& r : routes_) close(r.listen_fd);
  close(wake_fd_);
}

int ChaosProxy::add_route(int upstream_port) {
  int port = 0;
  const int fd = listener(port);
  index_.push_back(&routes_.emplace_back(fd, port, upstream_port));
  return port;
}

void ChaosProxy::start() { thread_ = std::thread([this] { loop(); }); }

void ChaosProxy::wake() {
  uint64_t one = 1;
  [[maybe_unused]] auto n = write(wake_fd_, &one, sizeof one);
}

void ChaosProxy::set_latency(int route, double delay_ms, double jitter_ms) {
  index_.at(route)->delay_ns = int64_t(delay_ms * kMs);
  index_.at(route)->jitter_ns = int64_t(jitter_ms * kMs);
  wake();
}
void ChaosProxy::set_partition(int route, bool on) {
  index_.at(route)->partition = on;
  wake();
}
void ChaosProxy::reset_connections(int route) {
  index_.at(route)->reset = true;
  wake();
}

void ChaosProxy::accept_on(int route) {
  Route& r = *index_[route];
  for (;;) {
    const int c = accept4(r.listen_fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (c < 0) return;
    // Must not block. A dead process refuses at once, but the published port of
    // a dead container can leave the connect hanging, and one hung connect in
    // this thread would freeze the traffic of every other worker.
    const int u = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    sockaddr_in a = loopback(r.upstream_port);
    const bool done = u >= 0 && connect(u, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
    if (u < 0 || (!done && errno != EINPROGRESS)) {
      if (u >= 0) close(u);
      close(c);
      continue;
    }
    no_delay(c);
    no_delay(u);
    Conn& conn = conns_.emplace_back();
    conn.route = route;
    conn.connecting = !done;
    conn.client = c;
    conn.upstream = u;
    conn.up.src = conn.down.dst = c;
    conn.up.dst = conn.down.src = u;
  }
}

void ChaosProxy::read_from(Conn& c, Pipe& p) {
  char buf[64 * 1024];
  while (p.queued < kMaxQueued) {
    const ssize_t n = recv(p.src, buf, sizeof buf, 0);
    if (n > 0) {
      const Route& r = *index_[c.route];
      int64_t release = now_ns() + r.delay_ns;
      if (int64_t j = r.jitter_ns) release += int64_t(rng_.uniform() * double(j));
      p.last_release = std::max(p.last_release, release);  // TCP never reorders
      p.queue.push_back({p.last_release, std::string(buf, size_t(n))});
      p.queued += size_t(n);
    } else if (n == 0) {
      p.eof = true;
      return;
    } else {
      if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) c.dead = true;
      return;
    }
  }
}

void ChaosProxy::write_to(Conn& c, Pipe& p, int64_t now) {
  while (!p.queue.empty() && p.queue.front().release_ns <= now) {
    Chunk& k = p.queue.front();
    const ssize_t n =
        send(p.dst, k.data.data() + p.offset, k.data.size() - p.offset, MSG_NOSIGNAL);
    if (n < 0) {
      if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) c.dead = true;
      return;
    }
    p.offset += size_t(n);
    p.queued -= size_t(n);
    if (p.offset == k.data.size()) p.queue.pop_front(), p.offset = 0;
  }
  if (p.eof && p.queue.empty() && !p.shut) {
    shutdown(p.dst, SHUT_WR);
    p.shut = true;
  }
}

void ChaosProxy::loop() {
  std::vector<pollfd> fds;
  while (!stop_) {
    fds.clear();
    fds.push_back({wake_fd_, POLLIN, 0});
    for (auto* r : index_) fds.push_back({r->listen_fd, short(r->partition ? 0 : POLLIN), 0});
    const size_t first = fds.size();
    int64_t now = now_ns(), next = INT64_MAX;
    for (auto& c : conns_) {
      const bool held = index_[c.route]->partition;
      short client = 0, upstream = 0;
      if (c.connecting) {
        client = POLLRDHUP;  // the caller may give up first
        upstream = POLLOUT;
      } else if (!held) {
        auto arm = [&](Pipe& p, short& src, short& dst) {
          if (!p.eof && p.queued < kMaxQueued) src |= POLLIN;
          if (!p.queue.empty()) {
            if (p.queue.front().release_ns <= now) dst |= POLLOUT;
            else next = std::min(next, p.queue.front().release_ns);
          }
        };
        arm(c.up, client, upstream);
        arm(c.down, upstream, client);
      }
      // fd -1 is skipped by poll. A held or half-closed socket must not be
      // polled with no events: POLLHUP would be reported forever.
      fds.push_back({client ? c.client : -1, client, 0});
      fds.push_back({upstream ? c.upstream : -1, upstream, 0});
    }
    timespec ts{}, *timeout = nullptr;
    if (next != INT64_MAX) {
      const int64_t d = std::max<int64_t>(0, next - now);
      ts = {d / 1'000'000'000, d % 1'000'000'000};
      timeout = &ts;
    }
    if (ppoll(fds.data(), fds.size(), timeout, nullptr) < 0 && errno != EINTR) return;
    if (fds[0].revents) {
      uint64_t v;
      [[maybe_unused]] auto n = read(wake_fd_, &v, sizeof v);
    }
    now = now_ns();
    size_t i = first;
    for (auto& c : conns_) {  // new connections are appended after this loop
      const short client = fds[i++].revents, upstream = fds[i++].revents;
      Route& r = *index_[c.route];
      if (c.connecting) {
        if (client) c.dead = true;
        if (!upstream) continue;
        int err = 0;
        socklen_t len = sizeof err;
        getsockopt(c.upstream, SOL_SOCKET, SO_ERROR, &err, &len);
        if (err) c.dead = true;
        c.connecting = false;
        continue;
      }
      if (r.partition) continue;
      if (client & (POLLIN | POLLHUP | POLLERR)) read_from(c, c.up);
      if (upstream & (POLLIN | POLLHUP | POLLERR)) read_from(c, c.down);
      write_to(c, c.up, now_ns());
      write_to(c, c.down, now_ns());
      if (c.up.shut && c.down.shut) c.dead = true;
    }
    for (size_t r = 0; r < index_.size(); ++r) {
      if (index_[r]->reset.exchange(false))
        for (auto& c : conns_)
          if (c.route == int(r)) c.dead = true;
      if (fds[1 + r].revents & POLLIN) accept_on(int(r));
    }
    conns_.remove_if([](Conn& c) {
      if (!c.dead) return false;
      linger l{1, 0};  // RST, so both ends see a hard failure
      setsockopt(c.client, SOL_SOCKET, SO_LINGER, &l, sizeof l);
      setsockopt(c.upstream, SOL_SOCKET, SO_LINGER, &l, sizeof l);
      close(c.client);
      close(c.upstream);
      return true;
    });
  }
}

}  // namespace dwh
