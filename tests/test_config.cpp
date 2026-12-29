#include <gtest/gtest.h>

#include <filesystem>

#include "harness/config.h"
#include "harness/launcher.h"
#include "platform/platform.h"

using namespace dwh;

namespace {
std::string suite(const std::string& body) {
  return "variants: {baseline: {command: [a]}, candidate: {command: [b]}}\n"
         "scenarios:\n  - name: s\n    workload: [{op: sort, size: 10}]\n" + body;
}
void rejects(const std::string& body, const std::string& why) {
  try {
    parse_suite(suite(body));
    FAIL() << "accepted: " << body;
  } catch (const ConfigError& e) {
    EXPECT_NE(std::string(e.what()).find(why), std::string::npos) << e.what();
  }
}
const std::string kOpen = "    load: {mode: open, rate_rps: 100, requests: 2000}\n";
const std::string kClosed = "    load: {mode: closed, concurrency: 4, requests: 2000}\n";
}  // namespace

TEST(Config, ShippedSuitesAreValid) {
  int n = 0;
  for (auto& e : std::filesystem::directory_iterator(std::string(SOURCE_DIR) + "/configs"))
    if (e.path().extension() == ".yaml") {
      EXPECT_NO_THROW(load_suite(e.path())) << e.path();
      ++n;
    }
  EXPECT_GE(n, 2);
}
TEST(Config, MisspeltKeysAreErrors) {
  rejects(kOpen + "    gates: {p99_ms: {max_regresion: 0.1}}\n", "unknown key");
  rejects(kOpen + "    limit: {error_rate: 0}\n", "unknown key 'limit'");
  rejects(kOpen + "    limits: {eror_rate: 0}\n", "unknown limit");
}
TEST(Config, LatencyGateNeedsOpenLoop) {
  rejects(kClosed + "    gates: {p99_ms: {max_regression: 0.1}}\n", "coordinated omission");
}
TEST(Config, ThroughputGateNeedsClosedLoop) {
  rejects(kOpen + "    gates: {throughput_rps: {max_regression: 0.1}}\n", "echoes rate_rps");
}
TEST(Config, GatesNeedRoundsAndSamples) {
  rejects("    rounds: 2\n" + kOpen + "    gates: {p50_ms: {max_regression: 0.1}}\n", "3 rounds");
  rejects("    load: {mode: open, rate_rps: 100, requests: 500}\n"
          "    gates: {p99_ms: {max_regression: 0.1}}\n", "1000 requests");
}
TEST(Config, FaultsAndPerformanceGatesDoNotMix) {
  rejects(kOpen + "    faults: [{type: kill, target: 0, at_progress: 0.5}]\n"
                  "    gates: {p50_ms: {max_regression: 0.1}}\n", "separate scenarios");
}
TEST(Config, RateAndConcurrencyAreExclusive) {
  rejects("    load: {mode: open, rate_rps: 10, concurrency: 4, requests: 10}\n", "closed load");
  rejects("    load: {mode: closed, concurrency: 4, rate_rps: 10, requests: 10}\n", "open load");
}
TEST(Config, FaultFieldsAreChecked) {
  rejects(kOpen + "    faults: [{type: kill, target: 9, at_progress: 0.5}]\n", "worker index");
  rejects(kOpen + "    faults: [{type: pause, target: 0, at_progress: 0.5}]\n", "duration_ms");
  rejects(kOpen + "    faults: [{type: kill, target: 0}]\n", "at_progress");
  rejects(kOpen + "    faults: [{type: meteor, at_progress: 0.5}]\n", "unknown fault type");
  rejects(kOpen + "    faults: [{type: stall_commit, target: 0, at_progress: 0.5, duration_ms: 10}]\n",
          "attempt_timeout_ms");
}
TEST(Config, CpuPinningNeedsSupport) {
  const std::string text = "workers: {count: 2, cpus: [\"0\", \"1\"]}\n" + suite(kOpen);
  if (platform::can_pin_cpus()) {
    EXPECT_NO_THROW(parse_suite(text));
    return;
  }
  try {
    parse_suite(text);
    FAIL() << "accepted workers.cpus";
  } catch (const ConfigError& e) {
    EXPECT_NE(std::string(e.what()).find("cpus is not supported on macOS"), std::string::npos) << e.what();
  }
}
TEST(Config, DockerLauncherNeedsLinuxHost) {
  const Suite s = parse_suite("launcher: docker\n" + suite(kOpen));
  if (platform::can_run_containers()) {
    EXPECT_NO_THROW(check_launcher(s));
    return;
  }
  try {
    check_launcher(s);
    FAIL() << "accepted launcher: docker";
  } catch (const ConfigError& e) {
    EXPECT_NE(std::string(e.what()).find("needs a Linux host"), std::string::npos) << e.what();
  }
}
