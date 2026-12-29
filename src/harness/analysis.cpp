#include "harness/analysis.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <nlohmann/json.hpp>
#include <sstream>

namespace dwh {
namespace {

std::string fmt(const char* f, double v) {
  if (std::isinf(v)) return "never";
  if (std::isnan(v)) return "n/a";
  char b[64];
  snprintf(b, sizeof b, f, v);
  return b;
}
std::string num(double v) {
  if (v == std::floor(v) && std::abs(v) < 1e6) return fmt("%.0f", v);
  const double a = std::abs(v);
  return fmt(a >= 1000 ? "%.0f" : a >= 100 ? "%.1f" : a >= 1 ? "%.2f" : "%.3f", v);
}

GateResult evaluate(const Gate& g, const std::vector<RunResult>& runs) {
  GateResult out;
  out.gate = g;
  std::map<int, std::pair<double, double>> pairs;
  std::map<int, int> have;
  for (auto& r : runs)
    if (auto it = r.metrics.find(g.metric); it != r.metrics.end()) {
      (r.variant == "baseline" ? pairs[r.round].first : pairs[r.round].second) = it->second;
      ++have[r.round];
    }
  const bool higher_is_better = g.metric == "throughput_rps";
  std::vector<double> diffs, base, cand;
  for (auto& [round, p] : pairs) {
    if (have[round] != 2) continue;
    base.push_back(p.first);
    cand.push_back(p.second);
    // Log ratios make +25% and -20% symmetric, and suit multiplicative noise.
    diffs.push_back(g.is_absolute ? p.second - p.first : std::log(p.second / p.first));
  }
  if (diffs.size() < 3) return out;
  out.baseline = stats::percentile(base, 50);
  out.candidate = stats::percentile(cand, 50);
  const auto ci = stats::paired_t(diffs);
  auto show = [&](double x) { return g.is_absolute ? x : std::expm1(x); };
  out.change = show(ci.estimate);
  out.change_low = show(ci.lower);
  out.change_high = show(ci.upper);
  const stats::Interval worse =
      higher_is_better ? stats::Interval{-ci.estimate, -ci.upper, -ci.lower} : ci;
  const double limit = g.is_absolute ? g.limit
                       : higher_is_better ? -std::log1p(-std::min(g.limit, 0.999))
                                          : std::log1p(g.limit);
  out.verdict = stats::judge(worse, limit);
  return out;
}

void add_unique(std::vector<std::string>& v, std::string s) {
  if (std::find(v.begin(), v.end(), s) == v.end()) v.push_back(std::move(s));
}

}  // namespace

const char* to_string(Status s) {
  switch (s) {
    case Status::kPass: return "PASS";
    case Status::kFail: return "FAIL";
    case Status::kInconclusive: return "INCONCLUSIVE";
    case Status::kInvalid: return "INVALID";
  }
  return "?";
}
int exit_code(Status s) { return static_cast<int>(s); }

ScenarioResult analyse(const Scenario& s, std::vector<RunResult> runs) {
  ScenarioResult r;
  r.scenario = &s;
  r.runs = std::move(runs);
  for (auto& run : r.runs) {
    const std::string where = run.variant + " round " + std::to_string(run.round + 1) + ": ";
    for (auto& v : run.violations) {
      if (run.variant == "candidate") r.failures.push_back("round " + std::to_string(run.round + 1) + ": " + v);
      else add_unique(r.invalid, where + v + " (the baseline is broken, so it cannot be a reference)");
    }
    for (auto& v : run.invalid) add_unique(r.invalid, where + v);
  }
  // A broken invariant is a fact whatever the timing was. A performance verdict
  // needs a trustworthy measurement.
  const bool correct = r.failures.empty();
  bool inconclusive = false;
  if (correct && r.invalid.empty())
    for (auto& g : s.gates) {
      r.gates.push_back(evaluate(g, r.runs));
      if (r.gates.back().verdict == stats::Verdict::kFail)
        r.failures.push_back(g.metric + " regressed beyond its limit");
      inconclusive |= r.gates.back().verdict == stats::Verdict::kInconclusive;
    }
  r.status = !r.failures.empty()  ? Status::kFail
             : !r.invalid.empty() ? Status::kInvalid
             : inconclusive       ? Status::kInconclusive
                                  : Status::kPass;
  return r;
}

Status overall(const std::vector<ScenarioResult>& all) {
  auto any = [&](Status s) {
    return std::any_of(all.begin(), all.end(), [&](auto& r) { return r.status == s; });
  };
  if (any(Status::kFail)) return Status::kFail;
  if (any(Status::kInvalid)) return Status::kInvalid;
  if (any(Status::kInconclusive)) return Status::kInconclusive;
  return Status::kPass;
}

std::string to_markdown(const Suite& suite, const std::vector<ScenarioResult>& all) {
  std::ostringstream o;
  o << "# " << (suite.name.empty() ? "Workload test" : suite.name) << ": "
    << to_string(overall(all)) << "\n\n";
  o << suite.workers << " workers x " << suite.threads << " thread(s), " << suite.launcher
    << " launcher, seed " << suite.seed << "\n\n";
  o << "| Scenario | Result | Why |\n|---|---|---|\n";
  for (auto& r : all) {
    std::string why = !r.failures.empty()  ? r.failures.front()
                      : !r.invalid.empty() ? r.invalid.front()
                      : r.status == Status::kInconclusive ? "too noisy to decide at this many rounds"
                                                          : "";
    const size_t more = std::max(r.failures.size(), size_t(1)) - 1;
    if (more) why += " (+" + std::to_string(more) + " more)";
    o << "| " << r.scenario->name << " | **" << to_string(r.status) << "** | " << why << " |\n";
  }
  for (auto& r : all) {
    o << "\n## " << r.scenario->name << ": " << to_string(r.status) << "\n\n";
    if (!r.gates.empty()) {
      o << "| Metric | Baseline | Candidate | Change | 90% interval | Limit | Result |\n"
           "|---|---:|---:|---:|---:|---:|---|\n";
      for (auto& g : r.gates) {
        const bool abs = g.gate.is_absolute;
        auto ch = [&](double v) { return abs ? fmt("%+.0f", v) : fmt("%+.1f%%", v * 100); };
        const std::string limit = abs ? fmt("%+.0f", g.gate.limit)
                                  : g.gate.metric == "throughput_rps"
                                      ? fmt("-%.0f%%", g.gate.limit * 100)
                                      : fmt("+%.0f%%", g.gate.limit * 100);
        o << "| " << g.gate.metric << " | " << num(g.baseline) << " | " << num(g.candidate)
          << " | " << ch(g.change) << " | " << ch(g.change_low) << " to " << ch(g.change_high)
          << " | " << limit << " | " << to_string(g.verdict) << " |\n";
      }
      o << "\n";
    }
    for (auto& f : r.failures) o << "- FAIL " << f << "\n";
    for (auto& f : r.invalid) o << "- INVALID " << f << "\n";
    if (!r.failures.empty() || !r.invalid.empty()) o << "\n";

    const bool faults = !r.scenario->faults.empty();
    std::vector<std::string> cols = {"p50_ms", "p95_ms", "p99_ms", "throughput_rps", "error_rate",
                                     "attempts_per_request", "commits_per_request",
                                     "cpu_ms_per_request"};
    if (faults) cols.insert(cols.end(), {"recovery_ms", "retries", "reexecuted", "effects_without_ack"});
    o << "| Run |";
    for (auto& c : cols) o << " " << c << " |";
    o << "\n|---|";
    for (size_t i = 0; i < cols.size(); ++i) o << "---:|";
    o << "\n";
    for (auto& run : r.runs) {
      o << "| " << run.variant << " " << run.round + 1 << " |";
      for (auto& c : cols) {
        auto it = run.metrics.find(c);
        o << " " << (it == run.metrics.end() ? "n/a" : num(it->second)) << " |";
      }
      o << "\n";
    }
    if (faults)
      for (auto& run : r.runs) {
        o << "\n" << run.variant << " " << run.round + 1 << " timeline:\n";
        for (auto& f : run.faults) {
          o << "- fault " << f.type;
          if (f.target >= 0) o << " on worker_" << f.target;
          o << (f.fired ? " at " + fmt("%.0f ms", f.at_ms) : std::string(" had no visible effect"));
          if (f.cleared_ms >= 0) o << ", lifted at " << fmt("%.0f ms", f.cleared_ms);
          o << "\n";
        }
        for (auto& e : run.events) o << "- " << e << "\n";
      }
  }
  return o.str();
}

std::string to_json(const Suite& suite, const std::vector<ScenarioResult>& all) {
  using nlohmann::json;
  auto finite = [](double v) { return std::isfinite(v) ? json(v) : json(nullptr); };
  json j = {{"suite", suite.name}, {"seed", suite.seed}, {"status", to_string(overall(all))}};
  j["scenarios"] = json::array();
  for (auto& r : all) {
    json s = {{"name", r.scenario->name}, {"status", to_string(r.status)},
              {"failures", r.failures}, {"invalid", r.invalid},
              {"gates", json::array()}, {"runs", json::array()}};
    for (auto& g : r.gates)
      s["gates"].push_back({{"metric", g.gate.metric}, {"limit", g.gate.limit},
                            {"absolute", g.gate.is_absolute},
                            {"baseline", finite(g.baseline)}, {"candidate", finite(g.candidate)},
                            {"change", finite(g.change)}, {"change_low", finite(g.change_low)},
                            {"change_high", finite(g.change_high)}, {"result", to_string(g.verdict)}});
    for (auto& run : r.runs) {
      json m = json::object(), f = json::array();
      for (auto& [k, v] : run.metrics) m[k] = finite(v);
      for (auto& x : run.faults)
        f.push_back({{"type", x.type}, {"target", x.target}, {"fired", x.fired},
                     {"at_ms", x.at_ms}, {"cleared_ms", x.cleared_ms}});
      s["runs"].push_back({{"variant", run.variant}, {"round", run.round}, {"metrics", m},
                           {"violations", run.violations}, {"invalid", run.invalid},
                           {"faults", f}, {"events", run.events}});
    }
    j["scenarios"].push_back(s);
  }
  return j.dump(2) + "\n";
}

}  // namespace dwh
