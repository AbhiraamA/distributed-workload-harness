#include <gtest/gtest.h>

#include "harness/analysis.h"

using namespace dwh;

namespace {
Scenario scenario(const std::string& metric, double limit) {
  Scenario s;
  s.name = "s";
  s.gates = {{metric, limit, false}};
  return s;
}
std::vector<RunResult> runs(const std::string& metric, std::vector<double> base,
                            std::vector<double> cand) {
  std::vector<RunResult> out;
  for (size_t i = 0; i < base.size(); ++i)
    for (bool b : {true, false}) {
      RunResult r;
      r.variant = b ? "baseline" : "candidate";
      r.round = int(i);
      r.metrics[metric] = b ? base[i] : cand[i];
      out.push_back(r);
    }
  return out;
}
}  // namespace

TEST(Analysis, ClearRegressionFails) {
  auto s = scenario("p99_ms", 0.1);
  auto r = analyse(s, runs("p99_ms", {10, 10.2, 9.9}, {20, 20.5, 19.9}));
  EXPECT_EQ(r.status, Status::kFail);
  EXPECT_NEAR(r.gates[0].change, 1.0, 0.05);
}
TEST(Analysis, NoiseIsInconclusiveNotAFailure) {
  auto s = scenario("p99_ms", 0.1);
  auto r = analyse(s, runs("p99_ms", {10, 14, 9}, {14, 10, 13}));
  EXPECT_EQ(r.status, Status::kInconclusive);
}
// The machine slowed threefold halfway through. Pairing removes it.
TEST(Analysis, DriftAcrossRoundsCancels) {
  auto s = scenario("p99_ms", 0.1);
  auto r = analyse(s, runs("p99_ms", {10, 10, 30, 30}, {10.1, 9.9, 30.2, 29.9}));
  EXPECT_EQ(r.status, Status::kPass);
}
TEST(Analysis, ThroughputDropsAreRegressionsAndGainsAreNot) {
  auto s = scenario("throughput_rps", 0.1);
  EXPECT_EQ(analyse(s, runs("throughput_rps", {100, 101, 99}, {70, 71, 69})).status, Status::kFail);
  EXPECT_EQ(analyse(s, runs("throughput_rps", {100, 101, 99}, {150, 151, 149})).status, Status::kPass);
}
TEST(Analysis, BrokenBaselineIsInvalidNotAPass) {
  auto s = scenario("p99_ms", 0.1);
  auto v = runs("p99_ms", {10, 10, 10}, {10, 10, 10});
  v[0].violations.push_back("lost");
  EXPECT_EQ(analyse(s, v).status, Status::kInvalid);
}
TEST(Analysis, CorrectnessFailureOutranksInvalidTiming) {
  auto s = scenario("p99_ms", 0.1);
  auto v = runs("p99_ms", {10, 10, 10}, {10, 10, 10});
  v[1].violations.push_back("lost");
  v[1].invalid.push_back("generator fell behind");
  EXPECT_EQ(analyse(s, v).status, Status::kFail);
}
TEST(Analysis, PerformanceIsNotJudgedOnAnInvalidMeasurement) {
  auto s = scenario("p99_ms", 0.1);
  auto v = runs("p99_ms", {10, 10, 10}, {90, 90, 90});
  v[1].invalid.push_back("generator fell behind");
  auto r = analyse(s, v);
  EXPECT_EQ(r.status, Status::kInvalid);
  EXPECT_TRUE(r.gates.empty());
}
