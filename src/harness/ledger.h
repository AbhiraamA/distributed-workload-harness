#pragma once
#include <grpcpp/grpcpp.h>

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/util.h"
#include "dwh.grpc.pb.h"

namespace dwh {

// The SUT's durable dependency, hosted by the harness. It dedupes on the key
// the SUT supplies and, separately, records every call by task id. That audit
// is what makes "ran twice", "took effect twice" and "acknowledged but never
// stored" three different, observable facts, even when the worker that did
// the work is dead.
class Ledger final : public v1::Ledger::Service {
 public:
  struct Task {
    uint32_t calls = 0;     // Commit RPCs seen
    uint32_t effects = 0;   // commits applied
    uint32_t executions = 0;  // distinct (incarnation, attempt) pairs that committed
    uint64_t digest = 0;    // hash of the first applied output
    bool conflicting = false;  // a later commit carried different bytes
    std::vector<uint64_t> seen;
  };

  // Starts serving; returns the bound address with host replaced by `host`.
  std::string start(const std::string& host);
  void stop();

  void set_errors(double rate, bool apply_first);
  void set_delay_ms(double ms) { delay_us_ = int64_t(ms * 1000); }
  // On the next commit applied for `worker_id`, call `kill` before replying,
  // so the effect exists and the worker can never report it.
  void arm_kill_after_commit(std::string worker_id, std::function<void()> kill);
  // Hold the next commit from `worker_id` for `ms` before applying it, freezing
  // the worker meanwhile. By then the client has given up and another worker
  // has done the task, so the held write arrives stale.
  void arm_stall_commit(std::string worker_id, int ms, std::function<void(bool frozen)> freeze);

  std::unordered_map<std::string, Task> audit() const;
  uint64_t calls() const { return calls_; }
  uint64_t injected_errors() const { return injected_; }
  int64_t last_call_ns() const { return last_call_; }

  grpc::Status Commit(grpc::ServerContext*, const v1::CommitRequest*, v1::CommitReply*) override;

 private:
  bool apply(const v1::CommitRequest&);

  mutable std::mutex m_;
  std::unordered_map<std::string, uint64_t> keys_;
  std::unordered_map<std::string, Task> tasks_;
  std::string armed_worker_, stall_worker_;
  std::function<void()> armed_kill_;
  std::function<void(bool)> armed_stall_;
  int stall_ms_ = 0;
  Rng rng_{0x4c6564676572};
  double error_rate_ = 0;
  bool apply_first_ = false;
  std::atomic<int64_t> delay_us_{0}, last_call_{0};
  std::atomic<uint64_t> calls_{0}, injected_{0};
  std::unique_ptr<grpc::Server> server_;
};

}  // namespace dwh
