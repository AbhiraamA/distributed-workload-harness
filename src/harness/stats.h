#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace dwh::stats {

// Nearest-rank percentile, p in (0, 100]. Always an observed value.
double percentile(std::vector<double> v, double p);
double mean(const std::vector<double>&);

double student_t_cdf(double t, double df);
double student_t_quantile(double p, double df);

struct Interval { double estimate, lower, upper; };

// Interval for the mean of per-round differences. `lower` and `upper` are each
// a one-sided 95% bound (together, a 90% interval).
Interval paired_t(const std::vector<double>& diffs, double confidence = 0.95);
// Same target by percentile bootstrap over rounds. Reported by the coverage
// test, not used for gating: with 5 rounds it is far too narrow.
Interval paired_bootstrap(const std::vector<double>& diffs, uint64_t seed, int resamples = 2000,
                          double confidence = 0.95);

enum class Verdict { kPass, kFail, kInconclusive };
const char* to_string(Verdict);
// Compares an interval on "how much worse" with the tolerated amount.
//   whole interval above the limit -> fail
//   whole interval at or below it  -> pass
//   limit inside the interval      -> inconclusive: the data cannot tell
Verdict judge(const Interval& worse_by, double limit);

// Median of pairwise slopes; unaffected by a few outlying samples.
double theil_sen(const std::vector<std::pair<double, double>>& xy);

struct Sample { double at_ms, latency_ms; bool ok; };
// Time from `fault_ms` until service is healthy again: the start of the first
// `stable` consecutive windows with no failure and p95 <= bound, where bound is
// `factor` times the pre-fault p99. nullopt if that never happens. Samples are
// placed by intended start, so requests stuck behind a stall count against it.
std::optional<double> recovery_ms(const std::vector<Sample>&, double fault_ms,
                                  double window_ms = 200, int stable = 5, double factor = 2);

}  // namespace dwh::stats
