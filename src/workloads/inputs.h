#pragma once
// Input generation is part of the contract, so the worker and the oracle share
// it. Nothing else is shared between them.
#include <cstdint>
#include <vector>

#include "common/util.h"

namespace dwh::inputs {

struct Matmul { std::vector<uint64_t> a, b; };
inline Matmul matmul(uint64_t seed, uint32_t n) {
  Rng r(seed);
  Matmul m;
  m.a.resize(size_t(n) * n);
  m.b.resize(size_t(n) * n);
  for (auto& x : m.a) x = r.next();
  for (auto& x : m.b) x = r.next();
  return m;
}

inline std::vector<uint64_t> sort(uint64_t seed, uint32_t n) {
  Rng r(seed ^ 0x50525400);
  std::vector<uint64_t> v(n);
  for (auto& x : v) x = r.next();
  return v;
}

struct Row { uint64_t key, value; };
inline std::vector<Row> rows(uint64_t seed, uint32_t n) {
  Rng r(seed ^ 0x526f7773);
  std::vector<Row> v(n);
  for (auto& x : v) x = {r.below(256), r.below(1'000'000)};
  return v;
}

}  // namespace dwh::inputs
