#include <signal.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>

#include "harness/analysis.h"
#include "harness/launcher.h"

using namespace dwh;

namespace {

const char* kUsage = R"(usage:
  dwh run --config SUITE.yaml [options]
  dwh validate --config SUITE.yaml

options:
  --baseline "CMD ARGS"    override the baseline command
  --candidate "CMD ARGS"   override the candidate command
  --baseline-image IMAGE   override the baseline image (docker launcher)
  --candidate-image IMAGE  override the candidate image (docker launcher)
  --aa                     use the baseline as the candidate, to measure noise
  --only NAME[,NAME]       run only these scenarios
  --out DIR                output directory (default: results)

exit codes: 0 pass, 1 fail, 2 inconclusive, 3 invalid measurement, 4 harness error,
            64 usage or config error
)";

void on_signal(int sig) {
  kill_all_processes_from_signal();
  _exit(128 + sig);
}

void write_file(const std::string& path, const std::string& text) {
  std::ofstream f(path);
  f << text;
  if (!f.flush()) throw std::runtime_error("cannot write " + path);
}

int run(int argc, char** argv) {
  const std::string cmd = argc > 1 ? argv[1] : "";
  if (cmd != "run" && cmd != "validate") {
    std::cerr << kUsage;
    return 64;
  }
  std::map<std::string, std::string> opt;
  static const std::set<std::string> kKnown = {"--config", "--baseline", "--candidate",
                                               "--baseline-image", "--candidate-image",
                                               "--only", "--out"};
  bool aa = false;
  for (int i = 2; i < argc; ++i) {
    const std::string k = argv[i];
    if (k == "--aa") { aa = true; continue; }
    if (!kKnown.contains(k) || i + 1 >= argc) throw ConfigError("bad option " + k);
    opt[k] = argv[++i];
  }
  if (!opt.contains("--config")) throw ConfigError("--config is required");
  Suite suite = load_suite(opt["--config"]);
  if (opt.contains("--baseline")) suite.baseline.command = split_command(opt["--baseline"]);
  if (opt.contains("--candidate")) suite.candidate.command = split_command(opt["--candidate"]);
  if (opt.contains("--baseline-image")) suite.baseline.image = opt["--baseline-image"];
  if (opt.contains("--candidate-image")) suite.candidate.image = opt["--candidate-image"];
  if (aa) suite.candidate = suite.baseline;
  if (opt.contains("--only")) {
    std::set<std::string> want;
    std::istringstream in(opt["--only"]);
    for (std::string w; std::getline(in, w, ',');) want.insert(w);
    for (auto& w : want)
      if (std::none_of(suite.scenarios.begin(), suite.scenarios.end(), [&](auto& s) { return s.name == w; }))
        throw ConfigError("no scenario named '" + w + "'");
    std::erase_if(suite.scenarios, [&](auto& s) { return !want.contains(s.name); });
  }
  if (cmd == "validate") {
    std::cout << "ok: " << suite.scenarios.size() << " scenario(s)\n";
    return 0;
  }

  check_launcher(suite);

  struct sigaction sa{};
  sa.sa_handler = on_signal;
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);
  signal(SIGPIPE, SIG_IGN);

  const std::string out = opt.contains("--out") ? opt["--out"] : "results";
  std::filesystem::create_directories(out);
  std::vector<ScenarioResult> all;
  for (const auto& s : suite.scenarios) {
    const auto inputs = build_inputs(s, suite.seed);
    std::vector<RunResult> runs;
    // Baseline and candidate alternate within every round, and which goes first
    // flips each round, so slow drift of the machine lands on both.
    Rng coin(suite.seed ^ hash_bytes(s.name));
    const bool flip = coin.next() & 1;
    for (int round = 0; round < s.rounds; ++round) {
      std::vector<std::string> order = {"candidate"};
      if (s.compare) {
        order = {"baseline", "candidate"};
        if ((round % 2 == 0) == flip) std::swap(order[0], order[1]);
      }
      for (auto& name : order) {
        std::cerr << s.name << " " << round + 1 << "/" << s.rounds << " " << name << " ... " << std::flush;
        runs.push_back(run_once(suite, s, name == "baseline" ? suite.baseline : suite.candidate,
                                name, round, inputs, out));
        auto& r = runs.back();
        std::cerr << (!r.violations.empty() ? "violation: " + r.violations.front()
                      : !r.invalid.empty()  ? "invalid: " + r.invalid.front()
                                            : "ok")
                  << "\n";
      }
    }
    all.push_back(analyse(s, std::move(runs)));
  }
  write_file(out + "/report.md", to_markdown(suite, all));
  write_file(out + "/report.json", to_json(suite, all));
  for (auto& r : all) {
    std::cout << to_string(r.status) << "  " << r.scenario->name << "\n";
    for (auto& g : r.gates) {
      char b[200];
      const double k = g.gate.is_absolute ? 1 : 100;
      snprintf(b, sizeof b, "        %-30s %10.3f -> %10.3f  %+8.1f%s [%+.1f, %+.1f]  %s\n",
               g.gate.metric.c_str(), g.baseline, g.candidate, g.change * k,
               g.gate.is_absolute ? "" : "%", g.change_low * k, g.change_high * k,
               stats::to_string(g.verdict));
      std::cout << b;
    }
    for (auto& f : r.failures) std::cout << "        " << f << "\n";
    for (auto& f : r.invalid) std::cout << "        invalid: " << f << "\n";
  }
  const Status st = overall(all);
  std::cout << "\n" << to_string(st) << "  (report: " << out << "/report.md)\n";
  return exit_code(st);
}

}  // namespace

int main(int argc, char** argv) {
  try {
    return run(argc, argv);
  } catch (const ConfigError& e) {
    std::cerr << "config error: " << e.what() << "\n";
    return 64;
  } catch (const std::exception& e) {
    kill_all_processes_from_signal();
    std::cerr << "error: " << e.what() << "\n";
    return 4;  // not 3: CI retries an invalid measurement, never an error
  }
}
