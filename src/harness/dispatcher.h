#pragma once
#include <grpcpp/grpcpp.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "common/util.h"
#include "dwh.grpc.pb.h"
#include "harness/config.h"

namespace dwh {

struct TaskInput {
  v1::Operation op;
  uint64_t seed;
  uint32_t size;
  std::string expected;
  uint64_t digest;
};

enum class Outcome : uint8_t { kPending, kOk, kDeadline, kAttempts, kBudget, kRejected };
const char* to_string(Outcome);

// One logical request. Its latency runs from `intended_ns`, the time the
// schedule said it should start, not from when it was finally sent.
struct Request {
  uint32_t input = 0;
  int64_t intended_ns = 0, admitted_ns = 0, first_send_ns = 0, done_ns = 0;
  uint16_t attempts = 0;
  int16_t worker = -1;
  Outcome outcome = Outcome::kPending;
  bool wrong_output = false;  // any acknowledged response with wrong bytes
  uint16_t outstanding = 0;
  int last_code = 0;
};

// Load generator and reference client. A single thread owns all request state;
// gRPC callbacks and the health checker only post events to it.
class Dispatcher {
 public:
  struct Event { int64_t t_ns; std::string what; };

  Dispatcher(const Scenario&, const std::vector<int>& ports, const std::vector<TaskInput>&,
             std::string run_id, uint64_t seed);
  ~Dispatcher();

  bool wait_ready(int timeout_ms);  // every worker answered Status
  void run();                       // returns when every attempt has finished
  bool workers_idle();              // reachable workers report nothing in flight

  void set_duplicate_rate(double r) { duplicate_rate_ = r; }
  void set_health_poll_ms(int ms) { health_poll_ms_ = ms; }
  std::string task_id(uint32_t i) const { return run_id_ + "-" + std::to_string(i); }

  std::function<void(uint32_t)> on_admit;  // called with each request index, in order

  const std::vector<Request>& requests() const { return requests_; }
  const std::vector<Event>& events() const { return events_; }
  uint64_t completed_by(int worker) const { return workers_[size_t(worker)]->completed; }
  int restarts_seen() const { return restarts_; }
  // How many attempts on `worker` ended with this gRPC code.
  uint64_t attempts_with(int worker, grpc::StatusCode c) const {
    const auto& m = workers_[size_t(worker)]->codes;
    const auto it = m.find(c);
    return it == m.end() ? 0 : it->second;
  }
  bool was_down(int worker) const { return workers_[size_t(worker)]->went_down; }
  uint64_t duplicates_sent() const { return duplicates_; }

 private:
  struct Call;
  struct WorkerState {
    std::shared_ptr<grpc::Channel> channel;
    std::unique_ptr<v1::Worker::Stub> stub;
    bool up = false, went_down = false;
    std::map<int, uint64_t> codes;
    int in_flight = 0, misses = 0;
    std::string incarnation;
    std::atomic<uint64_t> completed{0};
    std::atomic<bool> reachable{false};
    std::atomic<uint32_t> reported_in_flight{0};
    std::atomic<int64_t> status_ns{0};
    std::atomic<bool> polling{false};
  };
  struct Done { Call* call; int64_t t_ns; grpc::Status status; };
  struct Health { int worker; bool ok; std::string incarnation; };
  using Timer = std::pair<int64_t, uint32_t>;

  void send(uint32_t req, int64_t now, bool duplicate);
  void on_done(Done&);
  void on_health(const Health&);
  void finish(uint32_t req, Outcome, int64_t t);
  int pick_worker(int avoid);
  void health_loop();
  void mark(int worker, bool up, const char* why);

  const Scenario& s_;
  const std::vector<TaskInput>& inputs_;
  const std::string run_id_;
  Rng rng_;
  std::vector<std::unique_ptr<WorkerState>> workers_;
  std::vector<Request> requests_;
  std::vector<Event> events_;
  std::deque<uint32_t> pending_;
  std::priority_queue<Timer, std::vector<Timer>, std::greater<>> retries_;
  int in_flight_ = 0, rr_ = 0, restarts_ = 0;
  uint32_t finished_ = 0;
  uint64_t duplicates_ = 0;
  double budget_ = 0;
  std::atomic<double> duplicate_rate_{0};
  std::atomic<int> health_poll_ms_{100};

  std::mutex m_;
  std::condition_variable cv_;
  std::vector<Done> done_;
  std::vector<Health> health_;
  std::atomic<int> polls_{0};
  bool stop_ = false;
  std::thread health_thread_;
};

}  // namespace dwh
