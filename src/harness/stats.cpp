#include "harness/stats.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <stdexcept>

#include "common/util.h"

namespace dwh::stats {

double percentile(std::vector<double> v, double p) {
  if (v.empty()) return std::numeric_limits<double>::quiet_NaN();
  const size_t rank = size_t(std::ceil(p / 100 * double(v.size())));
  const size_t i = std::clamp<size_t>(rank, 1, v.size()) - 1;
  std::nth_element(v.begin(), v.begin() + long(i), v.end());
  return v[i];
}

double mean(const std::vector<double>& v) {
  return v.empty() ? std::numeric_limits<double>::quiet_NaN()
                   : std::accumulate(v.begin(), v.end(), 0.0) / double(v.size());
}

namespace {
// Regularised incomplete beta by Lentz's continued fraction.
double beta_cf(double a, double b, double x) {
  constexpr double kTiny = 1e-300;
  double c = 1, d = 1 - (a + b) * x / (a + 1);
  d = 1 / (std::abs(d) < kTiny ? kTiny : d);
  double h = d;
  for (int m = 1; m <= 500; ++m) {
    const double m2 = 2.0 * m;
    for (double num : {m * (b - m) * x / ((a + m2 - 1) * (a + m2)),
                       -(a + m) * (a + b + m) * x / ((a + m2) * (a + m2 + 1))}) {
      d = 1 + num * d;
      d = 1 / (std::abs(d) < kTiny ? kTiny : d);
      c = 1 + num / c;
      if (std::abs(c) < kTiny) c = kTiny;
      h *= d * c;
    }
    if (std::abs(d * c - 1) < 1e-14) break;
  }
  return h;
}
double inc_beta(double a, double b, double x) {
  if (x <= 0) return 0;
  if (x >= 1) return 1;
  const double front = std::exp(std::lgamma(a + b) - std::lgamma(a) - std::lgamma(b) +
                                a * std::log(x) + b * std::log1p(-x));
  return x < (a + 1) / (a + b + 2) ? front * beta_cf(a, b, x) / a
                                   : 1 - front * beta_cf(b, a, 1 - x) / b;
}
}  // namespace

double student_t_cdf(double t, double df) {
  const double tail = 0.5 * inc_beta(df / 2, 0.5, df / (df + t * t));
  return t > 0 ? 1 - tail : tail;
}

double student_t_quantile(double p, double df) {
  double lo = -1e4, hi = 1e4;
  for (int i = 0; i < 200; ++i) {
    const double mid = (lo + hi) / 2;
    (student_t_cdf(mid, df) < p ? lo : hi) = mid;
  }
  return (lo + hi) / 2;
}

Interval paired_t(const std::vector<double>& d, double confidence) {
  if (d.size() < 2) throw std::invalid_argument("paired_t needs at least 2 rounds");
  const double m = mean(d), n = double(d.size());
  double ss = 0;
  for (double x : d) ss += (x - m) * (x - m);
  const double half = student_t_quantile(confidence, n - 1) * std::sqrt(ss / (n - 1) / n);
  return {m, m - half, m + half};
}

Interval paired_bootstrap(const std::vector<double>& d, uint64_t seed, int resamples,
                          double confidence) {
  if (d.size() < 2) throw std::invalid_argument("paired_bootstrap needs at least 2 rounds");
  Rng rng(seed);
  std::vector<double> means(static_cast<size_t>(resamples));
  for (auto& m : means) {
    double s = 0;
    for (size_t i = 0; i < d.size(); ++i) s += d[rng.below(d.size())];
    m = s / double(d.size());
  }
  return {mean(d), percentile(means, 100 * (1 - confidence)), percentile(means, 100 * confidence)};
}

const char* to_string(Verdict v) {
  return v == Verdict::kPass ? "PASS" : v == Verdict::kFail ? "FAIL" : "INCONCLUSIVE";
}

Verdict judge(const Interval& w, double limit) {
  if (!std::isfinite(w.lower) || !std::isfinite(w.upper)) return Verdict::kInconclusive;
  if (w.lower > limit) return Verdict::kFail;
  if (w.upper <= limit) return Verdict::kPass;
  return Verdict::kInconclusive;
}

double theil_sen(const std::vector<std::pair<double, double>>& xy) {
  std::vector<double> slopes;
  for (size_t i = 0; i < xy.size(); ++i)
    for (size_t j = i + 1; j < xy.size(); ++j)
      if (xy[i].first != xy[j].first)
        slopes.push_back((xy[j].second - xy[i].second) / (xy[j].first - xy[i].first));
  return percentile(std::move(slopes), 50);
}

std::optional<double> recovery_ms(const std::vector<Sample>& all, double fault_ms,
                                  double window_ms, int stable, double factor) {
  std::vector<double> before;
  double last = fault_ms;
  for (auto& s : all) {
    if (s.at_ms < fault_ms && s.ok) before.push_back(s.latency_ms);
    last = std::max(last, s.at_ms);
  }
  if (before.empty()) return std::nullopt;
  const double bound = factor * percentile(before, 99);
  struct Window { std::vector<double> lat; bool failed = false; };
  std::vector<Window> w(size_t((last - fault_ms) / window_ms) + 1);
  for (auto& s : all) {
    if (s.at_ms < fault_ms) continue;
    Window& x = w[size_t((s.at_ms - fault_ms) / window_ms)];
    x.lat.push_back(s.latency_ms);
    x.failed |= !s.ok;
  }
  int run = 0;
  for (size_t i = 0; i < w.size(); ++i) {
    const bool healthy = !w[i].failed && (w[i].lat.empty() || percentile(w[i].lat, 95) <= bound);
    run = healthy ? run + 1 : 0;
    if (run == stable) return double(i + 1 - size_t(stable)) * window_ms;
  }
  return std::nullopt;
}

}  // namespace dwh::stats
