#pragma once
#include <atomic>
#include <cstdint>
#include <deque>
#include <list>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "common/util.h"
#include "platform/platform.h"

namespace dwh {

// One TCP proxy per worker. All client traffic to a worker crosses it, so
// network faults need no root, no `tc` and no cooperation from the SUT, and
// work the same for processes and containers.
//
// A partition holds bytes rather than discarding them, which is how TCP looks
// to an application when a route disappears and comes back: silence, then late
// delivery.
class ChaosProxy {
 public:
  ChaosProxy();
  ~ChaosProxy();
  ChaosProxy(const ChaosProxy&) = delete;

  // Adds a listener forwarding to 127.0.0.1:upstream_port; returns its port.
  int add_route(int upstream_port);
  void start();

  void set_latency(int route, double delay_ms, double jitter_ms);  // per direction
  void set_partition(int route, bool on);
  void reset_connections(int route);

 private:
  struct Chunk { int64_t release_ns; std::string data; };
  struct Pipe {  // one direction
    int src, dst;
    std::deque<Chunk> queue;
    size_t queued = 0, offset = 0;
    int64_t last_release = 0;
    bool eof = false, shut = false;
  };
  struct Conn { int route; int client, upstream; Pipe up, down; bool connecting = false, dead = false; };
  struct Route {
    int listen_fd, port, upstream_port;
    std::atomic<int64_t> delay_ns{0}, jitter_ns{0};
    std::atomic<bool> partition{false}, reset{false};
    Route(int l, int p, int u) : listen_fd(l), port(p), upstream_port(u) {}
  };

  void loop();
  void accept_on(int route);
  void read_from(Conn&, Pipe&);
  void write_to(Conn&, Pipe&, int64_t now);

  std::list<Route> routes_;
  std::vector<Route*> index_;
  std::list<Conn> conns_;
  Rng rng_{0x50726f7879};
  platform::Waker waker_;
  platform::Poller poller_;
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

// Asks the kernel for a free loopback port. Another process could take it
// before it is used; the worker then fails to bind and the run is retried.
int free_port();

}  // namespace dwh
