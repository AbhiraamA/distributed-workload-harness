#include "oracle/oracle.h"

#include <algorithm>
#include <array>
#include <queue>
#include <stdexcept>

#include "workloads/inputs.h"

namespace dwh::oracle {
namespace {

std::string matmul(uint64_t seed, uint32_t n) {  // dot products over a transpose
  auto in = inputs::matmul(seed, n);
  std::vector<uint64_t> t(in.b.size());
  for (size_t i = 0; i < n; ++i)
    for (size_t j = 0; j < n; ++j) t[j * n + i] = in.b[i * n + j];
  std::string out;
  out.reserve(size_t(n) * n * 8);
  for (size_t i = 0; i < n; ++i)
    for (size_t j = 0; j < n; ++j) {
      uint64_t s = 0;
      for (size_t k = 0; k < n; ++k) s += in.a[i * n + k] * t[j * n + k];
      put_u64(out, s);
    }
  return out;
}

std::string sort(uint64_t seed, uint32_t n) {  // heap instead of introsort
  auto v = inputs::sort(seed, n);
  std::priority_queue<uint64_t, std::vector<uint64_t>, std::greater<>> q(v.begin(), v.end());
  std::string out;
  for (; !q.empty(); q.pop()) put_u64(out, q.top());
  return out;
}

struct Agg { uint64_t count = 0, sum = 0, min = UINT64_MAX, max = 0; };
std::array<Agg, 256> totals(uint64_t seed, uint32_t n) {  // direct-indexed table
  std::array<Agg, 256> t{};
  for (const auto& r : inputs::rows(seed, n)) {
    Agg& a = t.at(r.key);
    a = {a.count + 1, a.sum + r.value, std::min(a.min, r.value), std::max(a.max, r.value)};
  }
  return t;
}

}  // namespace

std::string expected(v1::Operation op, uint64_t seed, uint32_t size) {
  std::string out;
  switch (op) {
    case v1::MATMUL: return matmul(seed, size);
    case v1::SORT: return sort(seed, size);
    case v1::JSON_PARSE: {
      auto t = totals(seed, size);
      for (uint64_t k = 0; k < t.size(); ++k)
        if (t[k].count) put_u64(out, k), put_u64(out, t[k].sum);
      return out;
    }
    case v1::AGGREGATE: {
      auto t = totals(seed, size);
      for (uint64_t k = 0; k < t.size(); ++k)
        if (t[k].count)
          for (uint64_t v : {k, t[k].count, t[k].sum, t[k].min, t[k].max}) put_u64(out, v);
      return out;
    }
    default: throw std::invalid_argument("oracle: unknown operation");
  }
}

bool freivalds(const std::vector<uint64_t>& a, const std::vector<uint64_t>& b,
               const std::vector<uint64_t>& c, uint32_t n, int trials, uint64_t seed) {
  Rng rng(seed);
  auto mul = [n](const std::vector<uint64_t>& m, const std::vector<uint64_t>& x) {
    std::vector<uint64_t> y(n, 0);
    for (size_t i = 0; i < n; ++i)
      for (size_t j = 0; j < n; ++j) y[i] += m[i * n + j] * x[j];
    return y;
  };
  for (int t = 0; t < trials; ++t) {
    std::vector<uint64_t> r(n);
    for (auto& x : r) x = rng.next();
    if (mul(a, mul(b, r)) != mul(c, r)) return false;
  }
  return true;
}

}  // namespace dwh::oracle
