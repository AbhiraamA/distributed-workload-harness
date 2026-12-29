#include "harness/runner.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <set>

#include "harness/launcher.h"
#include "harness/ledger.h"
#include "harness/proxy.h"
#include "harness/stats.h"
#include "oracle/oracle.h"

namespace dwh {
namespace {

// Runs timed actions on its own thread, so a slow `docker kill` never delays
// the load generator.
class Timeline {
 public:
  explicit Timeline(std::function<void(std::string)> on_error)
      : on_error_(std::move(on_error)), t_([this] { loop(); }) {}
  ~Timeline() {
    { std::lock_guard l(m_); stop_ = true; }
    cv_.notify_all();
    t_.join();
  }
  void at(int64_t t, std::function<void()> f) {
    { std::lock_guard l(m_); q_.emplace(t, std::move(f)); }
    cv_.notify_all();
  }
  // Runs everything still scheduled now, in order, and waits for it.
  void flush() {
    std::unique_lock l(m_);
    flush_ = true;
    cv_.notify_all();
    idle_.wait(l, [&] { return q_.empty() && !busy_; });
    flush_ = false;
  }

 private:
  void loop() {
    std::unique_lock l(m_);
    while (!stop_) {
      if (q_.empty()) { cv_.wait(l); continue; }
      auto it = q_.begin();
      if (!flush_ && it->first > now_ns()) { cv_.wait_until(l, to_steady(it->first)); continue; }
      auto f = std::move(it->second);
      q_.erase(it);
      busy_ = true;
      l.unlock();
      try {
        f();
      } catch (const std::exception& e) {
        on_error_(e.what());
      }
      l.lock();
      busy_ = false;
      if (q_.empty()) idle_.notify_all();
    }
  }
  std::mutex m_;
  std::condition_variable cv_, idle_;
  std::multimap<int64_t, std::function<void()>> q_;
  bool stop_ = false, flush_ = false, busy_ = false;
  std::function<void(std::string)> on_error_;
  std::thread t_;
};

struct Tally {
  uint64_t n = 0;
  std::string example;
  void add(const std::string& id) { if (n++ == 0) example = id; }
  void report(std::vector<std::string>& out, const std::string& what) const {
    if (n) out.push_back(what + ": " + std::to_string(n) + " (e.g. " + example + ")");
  }
};

}  // namespace

std::vector<TaskInput> build_inputs(const Scenario& s, uint64_t seed) {
  const double total = std::accumulate(s.workload.begin(), s.workload.end(), 0.0,
                                       [](double a, const WorkItem& w) { return a + w.weight; });
  Rng rng(seed ^ hash_bytes(s.name));
  std::vector<TaskInput> out;
  for (uint32_t k = 0; k < s.distinct_inputs; ++k) {
    double pos = (k + 0.5) / s.distinct_inputs * total;
    size_t i = 0;
    while (i + 1 < s.workload.size() && pos >= s.workload[i].weight) pos -= s.workload[i++].weight;
    const WorkItem& w = s.workload[i];
    TaskInput in{w.op, rng.next(), w.size, "", 0};
    in.expected = oracle::expected(in.op, in.seed, in.size);
    in.digest = hash_bytes(in.expected);
    out.push_back(std::move(in));
  }
  return out;
}

RunResult run_once(const Suite& suite, const Scenario& s, const Variant& v,
                   const std::string& variant_name, int round,
                   const std::vector<TaskInput>& inputs, const std::string& out_dir) {
  RunResult res;
  res.scenario = s.name;
  res.variant = variant_name;
  res.round = round;
  const std::string run_id = s.name + "-" + std::to_string(round) + "-" + variant_name;
  const std::string dir = out_dir + "/" + s.name + "/" + variant_name + "-" + std::to_string(round);
  std::filesystem::create_directories(dir);

  // The same round uses the same inputs and arrival times for both variants.
  const uint64_t seed = suite.seed * 1'000'003 + hash_bytes(s.name) + uint64_t(round);

  Ledger ledger;
  auto launcher = make_launcher(suite, v, run_id, dir);
  const std::string ledger_addr = ledger.start(launcher->ledger_host());
  ChaosProxy proxy;
  std::vector<int> ports;
  for (int i = 0; i < suite.workers; ++i) ports.push_back(proxy.add_route(launcher->port(i)));
  proxy.start();
  for (int i = 0; i < suite.workers; ++i) launcher->start(i, ledger_addr);

  Dispatcher d(s, ports, inputs, run_id, seed);
  d.set_health_poll_ms(20);
  if (!d.wait_ready(20'000)) {
    std::string why = "workers did not become ready within 20 s; see " + dir + "/worker_*.log";
    for (auto& e : launcher->collect_exits())
      why += "; worker_" + std::to_string(e.worker) + " " + e.reason;
    launcher->stop_all();
    ledger.stop();
    res.violations.push_back(why);
    return res;
  }
  d.set_health_poll_ms(100);

  // --- monitoring: resource samples, unexpected exits ----------------------
  std::mutex mon_m;
  std::vector<std::string> notes;
  std::vector<std::vector<std::pair<double, double>>> rss(size_t(suite.workers));
  std::set<int> memory_limited;
  Tally exits, memory_exits;
  std::atomic<bool> measuring{false}, stop_monitor{false};
  Timeline timeline([&](std::string e) {
    std::lock_guard l(mon_m);
    res.invalid.push_back("fault action failed: " + std::move(e));
  });  // destroyed before everything it refers to above
  std::mutex reap_m;
  auto reap = [&] {
    std::lock_guard whole(reap_m);
    for (auto& e : launcher->collect_exits()) {
      std::lock_guard l(mon_m);
      const bool expected = s.allow_worker_exits || memory_limited.contains(e.worker);
      const std::string msg = "worker_" + std::to_string(e.worker) + " " + e.reason;
      notes.push_back(msg + (expected ? " (allowed)" : " (unexpected)"));
      if (!expected) exits.add(msg);
      if (memory_limited.contains(e.worker)) memory_exits.add(msg);
      timeline.at(now_ns() + 300 * kMs, [&, w = e.worker] { launcher->start(w, ledger_addr); });
    }
  };
  auto monitor_once = [&] {
    reap();
    if (!measuring) return;
    for (int i = 0; i < suite.workers; ++i) {
      const auto u = launcher->usage(i);
      if (u.ok) rss[size_t(i)].push_back({double(d.completed_by(i)), double(u.memory_bytes)});
    }
  };
  std::thread monitor([&] {
    while (!stop_monitor) {
      monitor_once();
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  });
  auto total_cpu = [&] {
    double c = 0;
    for (int i = 0; i < suite.workers; ++i) c += launcher->usage(i).cpu_seconds;
    return c;
  };

  // --- faults: triggered by position in the workload, not wall time --------
  struct Live { int64_t fired = 0, cleared = 0; bool ok = false; };
  std::vector<Live> live(s.faults.size());
  std::mutex live_m;
  auto inject = [&](size_t k) {
    const Fault& f = s.faults[k];
    auto each_route = [&](auto fn) {
      for (int i = 0; i < suite.workers; ++i) if (f.target < 0 || f.target == i) fn(i);
    };
    auto fired = [&, k](bool ok = true) {
      std::lock_guard l(live_m);
      live[k].fired = now_ns();
      live[k].ok = ok;
    };
    auto until = [&, k](std::function<void()> undo) {
      timeline.at(now_ns() + f.duration_ms * kMs, [&, k, undo = std::move(undo)] {
        undo();
        std::lock_guard l(live_m);
        live[k].cleared = now_ns();
      });
    };
    auto restart = [&, k] {
      if (f.restart_after_ms < 0) return;
      timeline.at(now_ns() + f.restart_after_ms * kMs, [&, k] {
        launcher->start(s.faults[k].target, ledger_addr);
        std::lock_guard l(live_m);
        live[k].cleared = now_ns();
      });
    };
    switch (f.type) {
      case FaultType::kKill:
        fired();
        launcher->kill(f.target);
        restart();
        break;
      case FaultType::kKillAfterCommit:
        ledger.arm_kill_after_commit("worker_" + std::to_string(f.target), [&, fired, restart] {
          fired();
          launcher->kill(f.target);
          restart();
        });
        break;
      case FaultType::kStallCommit:
        ledger.arm_stall_commit("worker_" + std::to_string(f.target), f.duration_ms,
                                [&, fired, k](bool frozen) {
          if (frozen) fired();
          launcher->pause(f.target, frozen);
          std::lock_guard l(live_m);
          if (!frozen) live[k].cleared = now_ns();
        });
        break;
      case FaultType::kPause:
        fired();
        launcher->pause(f.target, true);
        until([&] { launcher->pause(f.target, false); });
        break;
      case FaultType::kCpuThrottle:
        fired();
        launcher->throttle(f.target, f.fraction);
        until([&] { launcher->throttle(f.target, 1); });
        break;
      case FaultType::kMemoryLimit:
        fired();
        { std::lock_guard l(mon_m); memory_limited.insert(f.target); }
        launcher->limit_memory(f.target, f.headroom_mb);
        until([&] {
          launcher->limit_memory(f.target, 0);
          // A worker killed just before the cap was lifted still died of it, so
          // account for it before exits start counting as unexpected again.
          std::this_thread::sleep_for(std::chrono::milliseconds(50));
          reap();
          std::lock_guard l(mon_m);
          memory_limited.erase(f.target);
        });
        break;
      case FaultType::kLatency:
        fired();
        each_route([&](int i) { proxy.set_latency(i, f.delay_ms, f.jitter_ms); });
        until([&, each_route] { each_route([&](int i) { proxy.set_latency(i, 0, 0); }); });
        break;
      case FaultType::kPartition:
        fired();
        each_route([&](int i) { proxy.set_partition(i, true); });
        until([&, each_route] { each_route([&](int i) { proxy.set_partition(i, false); }); });
        break;
      case FaultType::kConnectionReset:
        fired();
        each_route([&](int i) { proxy.reset_connections(i); });
        break;
      case FaultType::kStorageError:
        fired();
        ledger.set_errors(f.fraction, f.apply_before_error);
        until([&] { ledger.set_errors(0, false); });
        break;
      case FaultType::kStorageLatency:
        fired();
        ledger.set_delay_ms(f.delay_ms);
        until([&] { ledger.set_delay_ms(0); });
        break;
      case FaultType::kDuplicateDelivery:
        fired();
        d.set_duplicate_rate(f.fraction);
        until([&] { d.set_duplicate_rate(0); });
        break;
    }
  };

  double cpu_before = 0;
  std::vector<std::pair<uint32_t, size_t>> triggers;
  for (size_t k = 0; k < s.faults.size(); ++k)
    triggers.push_back({s.load.warmup + uint32_t(s.faults[k].at_progress * s.load.requests), k});
  d.on_admit = [&](uint32_t i) {
    if (i == s.load.warmup) timeline.at(0, [&] { cpu_before = total_cpu(); measuring = true; });
    for (auto& [at, fault] : triggers)
      if (at == i) timeline.at(0, [&inject, k = fault] { inject(k); });
  };

  d.run();

  const double cpu_after = total_cpu();
  measuring = false;
  timeline.flush();  // lift every fault still active
  // A paused or partitioned worker may still commit once released. Wait for
  // the system to go quiet so those late effects are in the audit.
  const int64_t quiet_from = now_ns(), min_quiet = (s.faults.empty() ? 200 : 700) * kMs;
  while (now_ns() - quiet_from < 5000 * kMs) {
    const int64_t t = now_ns();
    if (t - quiet_from >= min_quiet && t - ledger.last_call_ns() >= 200 * kMs && d.workers_idle())
      break;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  stop_monitor = true;
  monitor.join();
  monitor_once();
  timeline.flush();
  launcher->stop_all();
  ledger.stop();

  // --- correctness: compare what was acknowledged with what took effect ----
  const auto audit = ledger.audit();
  const auto& reqs = d.requests();
  Tally duplicate, lost, wrong_out, wrong_effect, unknown;
  uint64_t orphans = 0, reexecuted = 0, attempts = 0, failed = 0;
  std::set<std::string> known;
  std::vector<double> latency;
  std::vector<stats::Sample> samples;
  std::vector<double> lag;
  const int64_t t0 = reqs[s.load.warmup].intended_ns;
  int64_t last_done = t0;
  for (uint32_t i = 0; i < reqs.size(); ++i) {
    const Request& r = reqs[i];
    const std::string id = d.task_id(i);
    known.insert(id);
    const bool ok = r.outcome == Outcome::kOk;
    const auto a = audit.find(id);
    const uint32_t effects = a == audit.end() ? 0 : a->second.effects;
    if (effects > 1) duplicate.add(id);
    if (ok && effects == 0) lost.add(id);
    if (!ok && effects > 0) ++orphans;
    if (r.wrong_output) wrong_out.add(id);
    if (effects && (a->second.conflicting || a->second.digest != inputs[r.input].digest))
      wrong_effect.add(id);
    if (a != audit.end() && a->second.executions > 1) ++reexecuted;
    if (i < s.load.warmup) continue;
    attempts += r.attempts;
    failed += !ok;
    const double ms = double(r.done_ns - r.intended_ns) / kMs;
    latency.push_back(ms);
    samples.push_back({double(r.intended_ns - t0) / kMs, ms, ok});
    lag.push_back(double(r.admitted_ns - r.intended_ns) / kMs);
    last_done = std::max(last_done, r.done_ns);
  }
  for (auto& [id, _] : audit) if (!known.contains(id)) unknown.add(id);
  duplicate.report(res.violations, "task took effect more than once");
  lost.report(res.violations, "acknowledged but never stored");
  wrong_out.report(res.violations, "wrong output returned");
  wrong_effect.report(res.violations, "wrong output stored");
  unknown.report(res.violations, "effect for a task that was never sent");
  exits.report(res.violations, "worker exited on its own");

  // --- metrics -------------------------------------------------------------
  const double n = double(s.load.requests);
  auto& m = res.metrics;
  m["requests"] = n;
  m["failed"] = double(failed);
  m["error_rate"] = double(failed) / n;
  m["mean_ms"] = stats::mean(latency);
  m["p50_ms"] = stats::percentile(latency, 50);
  m["p95_ms"] = stats::percentile(latency, 95);
  m["p99_ms"] = stats::percentile(latency, 99);
  m["throughput_rps"] = (n - double(failed)) / (double(last_done - t0) / 1e9);
  m["retries"] = double(attempts) - n;
  m["attempts_per_request"] = double(attempts) / n;
  m["commits_per_request"] = double(ledger.calls()) / double(reqs.size());
  m["reexecuted"] = double(reexecuted);
  m["effects_without_ack"] = double(orphans);
  m["worker_restarts"] = d.restarts_seen();
  m["generator_lag_p99_ms"] = stats::percentile(lag, 99);
  m["cpu_ms_per_request"] = (cpu_after - cpu_before) * 1000 / n;
  std::vector<double> slopes;
  if (d.restarts_seen() == 0)
    for (auto& w : rss)
      if (w.size() >= 10)
        if (const double b = stats::theil_sen(w); std::isfinite(b)) slopes.push_back(b);
  if (!slopes.empty()) m["rss_growth_bytes_per_request"] = stats::mean(slopes);

  // Injecting a fault is not evidence that it did anything. Where there is a
  // cheap independent sign that it bit, require it: a scenario whose fault had
  // no effect proves nothing by passing.
  auto took_effect = [&](const Fault& f, const Live& l) {
    if (!l.ok) return false;
    auto any = [&](auto fn) {
      for (int i = 0; i < suite.workers; ++i) if ((f.target < 0 || f.target == i) && fn(i)) return true;
      return false;
    };
    // For faults that only slow things down: requests served by the target while
    // the fault was active must be clearly slower than before it.
    auto slower = [&] {
      std::vector<double> before, during;
      for (uint32_t i = s.load.warmup; i < reqs.size(); ++i) {
        const Request& r = reqs[i];
        const double ms = double(r.done_ns - r.intended_ns) / kMs;
        if (r.intended_ns < l.fired) before.push_back(ms);
        else if (r.intended_ns < l.cleared && (f.target < 0 || r.worker == f.target)) during.push_back(ms);
      }
      return during.size() >= 5 &&
             stats::percentile(during, 90) > 1.5 * stats::percentile(before, 90);
    };
    switch (f.type) {
      case FaultType::kPause:
      case FaultType::kPartition:
        return any([&](int i) {
          return d.was_down(i) || d.attempts_with(i, grpc::StatusCode::DEADLINE_EXCEEDED) > 0;
        });
      case FaultType::kKill:
      case FaultType::kKillAfterCommit:
      case FaultType::kConnectionReset:
        return any([&](int i) { return d.was_down(i); });
      case FaultType::kStallCommit: return reexecuted > 0;
      case FaultType::kMemoryLimit:
        return memory_exits.n > 0 ||
               any([&](int i) { return d.attempts_with(i, grpc::StatusCode::RESOURCE_EXHAUSTED) > 0; });
      case FaultType::kStorageError: return ledger.injected_errors() > 0;
      case FaultType::kDuplicateDelivery: return d.duplicates_sent() > 0;
      case FaultType::kLatency:
      case FaultType::kStorageLatency:
      case FaultType::kCpuThrottle: return slower();
    }
    return false;
  };
  double first_fault = -1;
  for (size_t k = 0; k < s.faults.size(); ++k) {
    FaultRecord fr;
    fr.type = to_string(s.faults[k].type);
    fr.target = s.faults[k].target;
    fr.fired = took_effect(s.faults[k], live[k]);
    if (live[k].fired) fr.at_ms = double(live[k].fired - t0) / kMs;
    if (live[k].cleared) fr.cleared_ms = double(live[k].cleared - t0) / kMs;
    if (!fr.fired) res.invalid.push_back("fault '" + fr.type + "' had no visible effect, so this run proves nothing");
    else if (first_fault < 0 || fr.at_ms < first_fault) first_fault = fr.at_ms;
    res.faults.push_back(fr);
  }
  if (first_fault >= 0 && s.load.mode == LoadMode::kOpen)
    m["recovery_ms"] = stats::recovery_ms(samples, first_fault).value_or(INFINITY);

  for (auto& [k, limit] : s.limits) {
    const auto it = m.find(k);
    if (it == m.end()) { res.invalid.push_back(k + " was not measured"); continue; }
    if (it->second > limit) {
      char buf[160];
      if (std::isinf(it->second)) snprintf(buf, sizeof buf, "service never recovered (limit %g ms)", limit);
      else snprintf(buf, sizeof buf, "%s = %.4g exceeds limit %.4g", k.c_str(), it->second, limit);
      res.violations.push_back(buf);
    }
  }
  if (s.load.mode == LoadMode::kOpen && m["generator_lag_p99_ms"] > suite.max_generator_lag_ms) {
    char buf[160];
    snprintf(buf, sizeof buf, "load generator fell behind schedule: p99 lag %.1f ms (limit %.1f)",
             m["generator_lag_p99_ms"], suite.max_generator_lag_ms);
    res.invalid.push_back(buf);
  }

  for (auto& e : d.events()) {
    char buf[32];
    snprintf(buf, sizeof buf, "%.0f ms: ", double(e.t_ns - t0) / kMs);
    res.events.push_back(buf + e.what);
  }
  res.events.insert(res.events.end(), notes.begin(), notes.end());

  std::ofstream csv(dir + "/requests.csv");
  csv << "task_id,op,intended_ms,sent_ms,done_ms,latency_ms,attempts,worker,outcome,last_grpc_code,"
         "effects,phase\n";
  for (uint32_t i = 0; i < reqs.size(); ++i) {
    const Request& r = reqs[i];
    const auto a = audit.find(d.task_id(i));
    auto rel = [&](int64_t t) { return t ? double(t - t0) / kMs : NAN; };
    csv << d.task_id(i) << ',' << v1::Operation_Name(inputs[r.input].op) << ',' << rel(r.intended_ns)
        << ',' << rel(r.first_send_ns) << ',' << rel(r.done_ns) << ','
        << double(r.done_ns - r.intended_ns) / kMs << ',' << r.attempts << ',' << r.worker << ','
        << to_string(r.outcome) << ',' << r.last_code << ','
        << (a == audit.end() ? 0 : a->second.effects) << ','
        << (i < s.load.warmup ? "warmup" : "measured") << '\n';
  }
  return res;
}

}  // namespace dwh
