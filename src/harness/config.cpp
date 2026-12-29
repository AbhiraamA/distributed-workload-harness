#include "harness/config.h"

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <set>
#include <sstream>

#include "platform/platform.h"

namespace dwh {
namespace {

const std::vector<std::pair<FaultType, const char*>> kFaults = {
    {FaultType::kKill, "kill"},
    {FaultType::kKillAfterCommit, "kill_after_commit"},
    {FaultType::kStallCommit, "stall_commit"},
    {FaultType::kPause, "pause"},
    {FaultType::kCpuThrottle, "cpu_throttle"},
    {FaultType::kMemoryLimit, "memory_limit"},
    {FaultType::kLatency, "latency"},
    {FaultType::kPartition, "partition"},
    {FaultType::kConnectionReset, "connection_reset"},
    {FaultType::kStorageError, "storage_error"},
    {FaultType::kStorageLatency, "storage_latency"},
    {FaultType::kDuplicateDelivery, "duplicate_delivery"},
};

[[noreturn]] void fail(const std::string& where, const std::string& what) {
  throw ConfigError(where + ": " + what);
}

// Unknown keys are errors. A misspelt threshold must not silently mean
// "no threshold".
void only(const YAML::Node& n, const std::string& where, const std::set<std::string>& allowed) {
  if (!n.IsMap()) fail(where, "expected a mapping");
  for (const auto& kv : n) {
    const auto k = kv.first.as<std::string>();
    if (!allowed.contains(k)) fail(where, "unknown key '" + k + "'");
  }
}

template <class T>
void get(const YAML::Node& n, const std::string& where, const char* key, T& out) {
  if (!n[key]) return;
  try {
    out = n[key].as<T>();
  } catch (const YAML::Exception&) {
    fail(where, std::string("bad value for '") + key + "'");
  }
}

Variant parse_variant(const YAML::Node& n, const std::string& where) {
  only(n, where, {"command", "image", "args"});
  Variant v;
  get(n, where, "command", v.command);
  get(n, where, "image", v.image);
  get(n, where, "args", v.args);
  return v;
}

Fault parse_fault(const YAML::Node& n, const std::string& where) {
  only(n, where, {"type", "target", "at_progress", "duration_ms", "restart_after_ms", "delay_ms",
                  "jitter_ms", "cpu_share", "rate", "headroom_mb", "apply_before_error"});
  Fault f{};
  std::string type;
  get(n, where, "type", type);
  auto it = std::find_if(kFaults.begin(), kFaults.end(), [&](auto& p) { return type == p.second; });
  if (it == kFaults.end()) fail(where, "unknown fault type '" + type + "'");
  f.type = it->first;
  f.target = -1;
  f.restart_after_ms = -1;
  get(n, where, "target", f.target);
  if (!n["at_progress"]) fail(where, "at_progress is required");
  get(n, where, "at_progress", f.at_progress);
  get(n, where, "duration_ms", f.duration_ms);
  get(n, where, "restart_after_ms", f.restart_after_ms);
  get(n, where, "delay_ms", f.delay_ms);
  get(n, where, "jitter_ms", f.jitter_ms);
  get(n, where, "cpu_share", f.fraction);
  get(n, where, "rate", f.fraction);
  get(n, where, "headroom_mb", f.headroom_mb);
  get(n, where, "apply_before_error", f.apply_before_error);
  return f;
}

Scenario parse_scenario(const YAML::Node& n, size_t index) {
  std::string where = "scenarios[" + std::to_string(index) + "]";
  only(n, where, {"name", "mode", "rounds", "workload", "distinct_inputs", "load", "client",
                  "faults", "gates", "limits", "allow_worker_exits"});
  Scenario s;
  get(n, where, "name", s.name);
  if (s.name.empty()) fail(where, "name is required");
  where = "scenario '" + s.name + "'";
  std::string mode = "compare";
  get(n, where, "mode", mode);
  if (mode != "compare" && mode != "verify") fail(where, "mode must be compare or verify");
  s.compare = mode == "compare";
  s.rounds = s.compare ? 5 : 1;
  get(n, where, "rounds", s.rounds);
  get(n, where, "distinct_inputs", s.distinct_inputs);
  get(n, where, "allow_worker_exits", s.allow_worker_exits);

  if (!n["workload"]) fail(where, "workload is required");
  for (const auto& w : n["workload"]) {
    only(w, where + " workload", {"op", "size", "weight"});
    WorkItem item;
    std::string op;
    get(w, where, "op", op);
    std::transform(op.begin(), op.end(), op.begin(), ::toupper);
    if (!v1::Operation_Parse(op, &item.op) || item.op == v1::OPERATION_UNSPECIFIED)
      fail(where, "unknown op '" + op + "'");
    get(w, where, "size", item.size);
    get(w, where, "weight", item.weight);
    s.workload.push_back(item);
  }

  if (auto l = n["load"]) {
    only(l, where + " load", {"mode", "rate_rps", "arrivals", "concurrency", "warmup_requests",
                              "requests", "max_in_flight"});
    std::string m = "open", arrivals = "poisson";
    get(l, where, "mode", m);
    if (m != "open" && m != "closed") fail(where, "load.mode must be open or closed");
    s.load.mode = m == "open" ? LoadMode::kOpen : LoadMode::kClosed;
    get(l, where, "arrivals", arrivals);
    if (arrivals != "poisson" && arrivals != "uniform")
      fail(where, "load.arrivals must be poisson or uniform");
    s.load.poisson = arrivals == "poisson";
    get(l, where, "rate_rps", s.load.rate_rps);
    get(l, where, "concurrency", s.load.concurrency);
    get(l, where, "warmup_requests", s.load.warmup);
    get(l, where, "requests", s.load.requests);
    get(l, where, "max_in_flight", s.load.max_in_flight);
  }
  if (auto c = n["client"]) {
    only(c, where + " client", {"attempt_timeout_ms", "deadline_ms", "max_attempts",
                                "backoff_base_ms", "backoff_max_ms", "retry_budget"});
    get(c, where, "attempt_timeout_ms", s.client.attempt_timeout_ms);
    get(c, where, "deadline_ms", s.client.deadline_ms);
    get(c, where, "max_attempts", s.client.max_attempts);
    get(c, where, "backoff_base_ms", s.client.backoff_base_ms);
    get(c, where, "backoff_max_ms", s.client.backoff_max_ms);
    get(c, where, "retry_budget", s.client.retry_budget);
  }
  if (auto f = n["faults"])
    for (size_t i = 0; i < f.size(); ++i)
      s.faults.push_back(parse_fault(f[i], where + " faults[" + std::to_string(i) + "]"));
  if (auto g = n["gates"]) {
    if (!g.IsMap()) fail(where, "gates must be a mapping");
    for (const auto& kv : g) {
      Gate gate;
      gate.metric = kv.first.as<std::string>();
      const std::string w = where + " gate '" + gate.metric + "'";
      only(kv.second, w, {"max_regression", "max_increase"});
      if (kv.second.size() != 1) fail(w, "set exactly one of max_regression, max_increase");
      gate.is_absolute = bool(kv.second["max_increase"]);
      get(kv.second, w, gate.is_absolute ? "max_increase" : "max_regression", gate.limit);
      s.gates.push_back(gate);
    }
  }
  if (auto l = n["limits"]) {
    if (!l.IsMap()) fail(where, "limits must be a mapping");
    for (const auto& kv : l) {
      double v = 0;
      get(l, where + " limits", kv.first.as<std::string>().c_str(), v);
      s.limits[kv.first.as<std::string>()] = v;
    }
  }
  return s;
}

}  // namespace

const char* to_string(FaultType t) {
  for (auto& [k, v] : kFaults)
    if (k == t) return v;
  return "?";
}

std::vector<std::string> split_command(const std::string& s) {
  std::istringstream in(s);
  std::vector<std::string> v;
  for (std::string w; in >> w;) v.push_back(w);
  return v;
}

Suite parse_suite(const std::string& text) {
  YAML::Node n;
  try {
    n = YAML::Load(text);
  } catch (const YAML::Exception& e) {
    throw ConfigError(std::string("YAML: ") + e.what());
  }
  only(n, "suite", {"name", "seed", "launcher", "workers", "max_generator_lag_ms", "docker",
                    "variants", "scenarios"});
  Suite s;
  get(n, "suite", "name", s.name);
  get(n, "suite", "seed", s.seed);
  get(n, "suite", "launcher", s.launcher);
  get(n, "suite", "max_generator_lag_ms", s.max_generator_lag_ms);
  if (auto w = n["workers"]) {
    only(w, "workers", {"count", "threads", "cpus"});
    get(w, "workers", "count", s.workers);
    get(w, "workers", "threads", s.threads);
    get(w, "workers", "cpus", s.worker_cpus);
  }
  if (auto d = n["docker"]) {
    only(d, "docker", {"cpus", "memory_mb"});
    get(d, "docker", "cpus", s.docker_cpus);
    get(d, "docker", "memory_mb", s.docker_memory_mb);
  }
  if (auto v = n["variants"]) {
    only(v, "variants", {"baseline", "candidate"});
    if (v["baseline"]) s.baseline = parse_variant(v["baseline"], "baseline");
    if (v["candidate"]) s.candidate = parse_variant(v["candidate"], "candidate");
  }
  if (!n["scenarios"] || !n["scenarios"].IsSequence()) fail("suite", "scenarios is required");
  for (size_t i = 0; i < n["scenarios"].size(); ++i)
    s.scenarios.push_back(parse_scenario(n["scenarios"][i], i));
  validate(s);
  return s;
}

Suite load_suite(const std::string& path) {
  std::ifstream f(path);
  if (!f) throw ConfigError("cannot read " + path);
  std::stringstream b;
  b << f.rdbuf();
  return parse_suite(b.str());
}

void validate(const Suite& s) {
  static const std::set<std::string> kLatency = {"p50_ms", "p95_ms", "p99_ms", "mean_ms"};
  static const std::set<std::string> kLimits = {
      "error_rate", "attempts_per_request", "commits_per_request", "recovery_ms",
      "p50_ms", "p95_ms", "p99_ms"};
  if (s.launcher != "process" && s.launcher != "docker")
    fail("suite", "launcher must be process or docker");
  if (s.workers < 1 || s.workers > 64) fail("workers", "count must be 1 to 64");
  if (s.threads < 1) fail("workers", "threads must be at least 1");
  if (!s.worker_cpus.empty() && int(s.worker_cpus.size()) != s.workers)
    fail("workers", "cpus needs one entry per worker");
  if (!s.worker_cpus.empty() && !platform::can_pin_cpus())
    fail("workers", "cpus is not supported on macOS, which cannot pin a process to CPUs; remove it");
  if (s.scenarios.empty()) fail("suite", "no scenarios");
  std::set<std::string> names;
  for (const auto& c : s.scenarios) {
    const std::string w = "scenario '" + c.name + "'";
    if (!names.insert(c.name).second) fail(w, "duplicate name");
    if (c.name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") !=
        std::string::npos)
      fail(w, "names may use letters, digits, _ and - only");
    if (c.workload.empty()) fail(w, "workload is required");
    for (auto& i : c.workload)
      if (i.size == 0 || i.weight <= 0) fail(w, "workload size and weight must be positive");
    if (c.distinct_inputs < c.workload.size())
      fail(w, "distinct_inputs must be at least the number of workload entries");
    if (c.load.requests == 0) fail(w, "load.requests is required");
    const bool open = c.load.mode == LoadMode::kOpen;
    if (open && c.load.rate_rps <= 0) fail(w, "open load needs rate_rps");
    if (open && c.load.concurrency) fail(w, "concurrency belongs to closed load");
    if (!open && c.load.concurrency == 0) fail(w, "closed load needs concurrency");
    if (!open && c.load.rate_rps > 0) fail(w, "rate_rps belongs to open load");
    if (c.rounds < 1) fail(w, "rounds must be at least 1");
    if (c.client.max_attempts < 1 || c.client.attempt_timeout_ms < 1 ||
        c.client.deadline_ms < c.client.attempt_timeout_ms)
      fail(w, "client: need max_attempts >= 1 and deadline_ms >= attempt_timeout_ms");
    if (!c.gates.empty() && !c.compare) fail(w, "gates need mode: compare; use limits in verify");
    if (!c.gates.empty() && c.rounds < 3)
      fail(w, "gates need at least 3 rounds; one run each cannot separate a change from noise");
    if (!c.gates.empty() && !c.faults.empty())
      fail(w, "do not gate performance on a run with faults; put them in separate scenarios");
    for (const auto& g : c.gates) {
      const bool latency = kLatency.contains(g.metric);
      const bool relative = latency || g.metric == "throughput_rps" || g.metric == "cpu_ms_per_request";
      if (!relative && g.metric != "rss_growth_bytes_per_request")
        fail(w, "unknown gate metric '" + g.metric + "'");
      if (relative == g.is_absolute)
        fail(w, g.metric + (relative ? " takes max_regression" : " takes max_increase"));
      if (g.limit <= 0) fail(w, g.metric + ": limit must be positive");
      if (latency && !open)
        fail(w, g.metric + ": closed-loop latency hides stalls (coordinated omission); use open load");
      if (g.metric == "throughput_rps" && open)
        fail(w, "throughput_rps under open load only echoes rate_rps; use closed load");
      if (g.metric == "p99_ms" && c.load.requests < 1000)
        fail(w, "p99_ms needs at least 1000 requests per run");
      if (g.metric == "p95_ms" && c.load.requests < 200)
        fail(w, "p95_ms needs at least 200 requests per run");
    }
    for (const auto& [k, v] : c.limits) {
      if (!kLimits.contains(k)) fail(w, "unknown limit '" + k + "'");
      if (v < 0) fail(w, k + ": limit must not be negative");
      if (k == "recovery_ms" && (c.faults.empty() || !open))
        fail(w, "recovery_ms needs open load and a fault");
    }
    for (const auto& f : c.faults) {
      const std::string fw = w + " fault " + to_string(f.type);
      if (f.at_progress <= 0 || f.at_progress >= 1) fail(fw, "at_progress must be between 0 and 1");
      const bool worker_fault =
          f.type == FaultType::kKill || f.type == FaultType::kKillAfterCommit ||
          f.type == FaultType::kStallCommit || f.type == FaultType::kPause || f.type == FaultType::kCpuThrottle ||
          f.type == FaultType::kMemoryLimit;
      if (worker_fault && f.target < 0) fail(fw, "target is required");
      if (f.target >= s.workers) fail(fw, "target is not a worker index");
      const bool instant = f.type == FaultType::kKill || f.type == FaultType::kKillAfterCommit ||
                           f.type == FaultType::kConnectionReset;
      if (!instant && f.duration_ms <= 0) fail(fw, "duration_ms is required");
      if (instant && f.duration_ms) fail(fw, "takes no duration_ms");
      const bool needs_fraction = f.type == FaultType::kCpuThrottle ||
                                  f.type == FaultType::kStorageError ||
                                  f.type == FaultType::kDuplicateDelivery;
      if (needs_fraction && (f.fraction <= 0 || f.fraction > 1))
        fail(fw, "cpu_share / rate must be in (0, 1]");
      if ((f.type == FaultType::kLatency || f.type == FaultType::kStorageLatency) && f.delay_ms <= 0)
        fail(fw, "delay_ms is required");
      if (f.type == FaultType::kStallCommit && f.duration_ms <= c.client.attempt_timeout_ms)
        fail(fw, "duration_ms must exceed client.attempt_timeout_ms, or the task is never reassigned");
      if (f.type == FaultType::kMemoryLimit && f.headroom_mb <= 0)
        fail(fw, "headroom_mb is required");
    }
  }
}

}  // namespace dwh
