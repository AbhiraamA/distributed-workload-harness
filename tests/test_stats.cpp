#include <gtest/gtest.h>

#include <cmath>

#include "common/util.h"
#include "harness/stats.h"

using namespace dwh;
using namespace dwh::stats;

TEST(Percentile, NearestRank) {
  std::vector<double> v;
  for (int i = 100; i >= 1; --i) v.push_back(i);
  EXPECT_EQ(percentile(v, 50), 50);
  EXPECT_EQ(percentile(v, 95), 95);
  EXPECT_EQ(percentile(v, 99), 99);
  EXPECT_EQ(percentile(v, 100), 100);
  EXPECT_EQ(percentile({7}, 99), 7);
  EXPECT_TRUE(std::isnan(percentile({}, 50)));
}

TEST(StudentT, MatchesPublishedTable) {
  EXPECT_NEAR(student_t_quantile(0.95, 4), 2.1318, 1e-3);
  EXPECT_NEAR(student_t_quantile(0.95, 9), 1.8331, 1e-3);
  EXPECT_NEAR(student_t_quantile(0.975, 2), 4.3027, 1e-3);
  EXPECT_NEAR(student_t_quantile(0.95, 1000), 1.6464, 1e-3);
  EXPECT_NEAR(student_t_cdf(0, 5), 0.5, 1e-12);
}

namespace {
double gauss(Rng& r) {
  return std::sqrt(-2 * std::log(1 - r.uniform())) * std::cos(2 * M_PI * r.uniform());
}
}  // namespace

// Why gating uses a t interval and not a percentile bootstrap: with
// five rounds, a nominal 95% bootstrap bound is wrong far more than 5% of the
// time.
TEST(Intervals, CoverageAtFiveRounds) {
  Rng r(1);
  const int trials = 4000;
  int t_miss = 0, boot_miss = 0;
  for (int k = 0; k < trials; ++k) {
    std::vector<double> d(5);
    for (auto& x : d) x = 0.1 * gauss(r);  // true mean 0
    t_miss += paired_t(d).lower > 0;
    boot_miss += paired_bootstrap(d, r.next(), 500).lower > 0;
  }
  const double t_rate = double(t_miss) / trials, boot_rate = double(boot_miss) / trials;
  RecordProperty("t_false_alarm_rate", std::to_string(t_rate));
  RecordProperty("bootstrap_false_alarm_rate", std::to_string(boot_rate));
  printf("false alarms at a nominal 5%%: t %.1f%%, bootstrap %.1f%%\n", t_rate * 100, boot_rate * 100);
  EXPECT_NEAR(t_rate, 0.05, 0.015);
  EXPECT_GT(boot_rate, 0.08);
}

TEST(Judge, ThreeOutcomes) {
  EXPECT_EQ(judge({0.02, 0.01, 0.03}, 0.10), Verdict::kPass);
  EXPECT_EQ(judge({0.50, 0.30, 0.70}, 0.10), Verdict::kFail);
  EXPECT_EQ(judge({0.12, 0.05, 0.20}, 0.10), Verdict::kInconclusive);
  EXPECT_EQ(judge({0.05, -NAN, NAN}, 0.10), Verdict::kInconclusive);
}

TEST(TheilSen, IgnoresOutliers) {
  std::vector<std::pair<double, double>> xy;
  for (int i = 0; i < 40; ++i) xy.push_back({i, 3.0 * i + 5});
  xy[7].second = 1e6;
  xy[20].second = -1e6;
  EXPECT_NEAR(theil_sen(xy), 3.0, 1e-9);
}

namespace {
std::vector<Sample> steady_with_stall(double from, double to, double ms) {
  std::vector<Sample> v;
  for (double t = -1000; t < 5000; t += 5) v.push_back({t, t >= from && t < to ? ms : 2.0, true});
  return v;
}
}  // namespace

TEST(Recovery, MeasuresUntilHealthyAgain) {
  auto r = recovery_ms(steady_with_stall(0, 900, 300), 0, 200);
  ASSERT_TRUE(r);
  EXPECT_EQ(*r, 1000);  // the window from 800 to 1000 ms is still degraded
}
TEST(Recovery, ZeroWhenNothingDegraded) {
  EXPECT_EQ(recovery_ms(steady_with_stall(0, 0, 0), 0).value(), 0);
}
TEST(Recovery, NeverRecovers) {
  EXPECT_FALSE(recovery_ms(steady_with_stall(0, 9999, 300), 0));
}
TEST(Recovery, FailuresKeepAWindowUnhealthy) {
  auto v = steady_with_stall(0, 0, 0);
  for (auto& s : v) if (s.at_ms == 500) s.ok = false;
  // Healthy at 0 and 200 only, so five in a row start after the failure.
  EXPECT_EQ(recovery_ms(v, 0).value(), 600);
}
