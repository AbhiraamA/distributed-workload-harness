#include "workloads/kernels.h"

#include <algorithm>
#include <map>
#include <nlohmann/json.hpp>
#include <unordered_map>

#include "workloads/inputs.h"

namespace dwh::kernels {

std::string matmul(uint64_t seed, uint32_t n) {
  auto in = inputs::matmul(seed, n);
  std::vector<uint64_t> c(size_t(n) * n);
  for (size_t i = 0; i < n; ++i)
    for (size_t j = 0; j < n; ++j) {
      uint64_t s = 0;
      for (size_t k = 0; k < n; ++k) s += in.a[i * n + k] * in.b[k * n + j];
      c[i * n + j] = s;
    }
  return pack_u64(c);
}

std::string sort(uint64_t seed, uint32_t n) {
  auto v = inputs::sort(seed, n);
  std::sort(v.begin(), v.end());
  return pack_u64(v);
}

// Build a JSON document, parse it back, total the values per key.
std::string json_parse(uint64_t seed, uint32_t n) {
  std::string text = "[";
  uint64_t id = 0;
  for (const auto& r : inputs::rows(seed, n)) {
    if (id) text += ',';
    text += "{\"id\":" + std::to_string(id++) + ",\"key\":\"k" + std::to_string(r.key) +
            "\",\"value\":" + std::to_string(r.value) + "}";
  }
  text += ']';
  std::map<uint64_t, uint64_t> sums;
  for (const auto& rec : nlohmann::json::parse(text))
    sums[std::stoull(rec["key"].get_ref<const std::string&>().substr(1))] +=
        rec["value"].get<uint64_t>();
  std::string out;
  for (auto [k, s] : sums) put_u64(out, k), put_u64(out, s);
  return out;
}

std::string aggregate(uint64_t seed, uint32_t n) {
  struct Agg { uint64_t count = 0, sum = 0, min = UINT64_MAX, max = 0; };
  std::unordered_map<uint64_t, Agg> m;
  for (const auto& r : inputs::rows(seed, n)) {
    auto& a = m[r.key];
    a.count++;
    a.sum += r.value;
    a.min = std::min(a.min, r.value);
    a.max = std::max(a.max, r.value);
  }
  std::vector<uint64_t> keys;
  for (auto& [k, _] : m) keys.push_back(k);
  std::sort(keys.begin(), keys.end());  // hash order is not part of the contract
  std::string out;
  for (uint64_t k : keys)
    for (uint64_t v : {k, m[k].count, m[k].sum, m[k].min, m[k].max}) put_u64(out, v);
  return out;
}

}  // namespace dwh::kernels
