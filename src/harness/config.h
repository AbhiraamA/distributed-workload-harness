#pragma once
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include "dwh.pb.h"

namespace dwh {

struct ConfigError : std::runtime_error { using std::runtime_error::runtime_error; };

struct WorkItem {
  v1::Operation op = v1::MATMUL;
  uint32_t size = 0;
  double weight = 1;
};

enum class LoadMode { kOpen, kClosed };

struct Load {
  LoadMode mode = LoadMode::kOpen;
  double rate_rps = 0;       // open: offered rate
  bool poisson = true;       // open: Poisson arrivals, else evenly spaced
  uint32_t concurrency = 0;  // closed: requests kept in flight
  uint32_t warmup = 0;       // requests sent first and left out of every metric
  uint32_t requests = 0;     // measured requests
  uint32_t max_in_flight = 256;  // open: cap; excess waits and the wait counts
};

struct ClientPolicy {
  int attempt_timeout_ms = 1000;
  int deadline_ms = 5000;  // whole logical request, retries included
  int max_attempts = 5;
  int backoff_base_ms = 20;
  int backoff_max_ms = 500;
  double retry_budget = 0.2;  // retries earned per request, on top of a small burst
};

enum class FaultType {
  kKill, kKillAfterCommit, kStallCommit, kPause, kCpuThrottle, kMemoryLimit, kLatency, kPartition,
  kConnectionReset, kStorageError, kStorageLatency, kDuplicateDelivery
};
const char* to_string(FaultType);

struct Fault {
  FaultType type;
  int target = -1;           // worker index; -1 means every worker (network faults)
  double at_progress = 0;    // fraction of measured requests admitted
  int duration_ms = 0;
  int restart_after_ms = -1; // kill: -1 leaves the worker dead
  double delay_ms = 0, jitter_ms = 0;
  double fraction = 0;       // cpu share, error rate or duplicate rate
  int headroom_mb = 0;
  bool apply_before_error = false;  // storage_error: commit first, then report failure
};

struct Gate {
  std::string metric;
  double limit = 0;  // relative (0.10 = 10%) or absolute, see is_absolute
  bool is_absolute = false;
};

struct Scenario {
  std::string name;
  bool compare = true;  // compare baseline and candidate; false = verify candidate only
  int rounds = 5;
  std::vector<WorkItem> workload;
  uint32_t distinct_inputs = 32;
  Load load;
  ClientPolicy client;
  std::vector<Fault> faults;
  std::vector<Gate> gates;                // compare: statistical, needs both variants
  std::map<std::string, double> limits;   // every run must satisfy these
  bool allow_worker_exits = false;
};

struct Variant {
  std::vector<std::string> command;  // process launcher
  std::string image;                 // docker launcher
  std::vector<std::string> args;
};

struct Suite {
  std::string name;
  uint64_t seed = 1;
  std::string launcher = "process";
  int workers = 2, threads = 1;
  double max_generator_lag_ms = 10;
  std::vector<std::string> worker_cpus;  // optional taskset / cpuset list per worker
  double docker_cpus = 1;
  int docker_memory_mb = 512;
  Variant baseline, candidate;
  std::vector<Scenario> scenarios;
};

Suite parse_suite(const std::string& yaml_text);
Suite load_suite(const std::string& path);
void validate(const Suite&);
std::vector<std::string> split_command(const std::string&);

}  // namespace dwh
