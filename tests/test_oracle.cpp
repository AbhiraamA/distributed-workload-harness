#include <gtest/gtest.h>

#include "oracle/oracle.h"
#include "workloads/inputs.h"
#include "workloads/kernels.h"

using namespace dwh;

namespace {
std::vector<uint64_t> unpack(const std::string& s) {
  std::vector<uint64_t> v(s.size() / 8);
  std::memcpy(v.data(), s.data(), s.size());  // little-endian hosts only, like the harness
  return v;
}
}  // namespace

// Two independent implementations must agree byte for byte.
TEST(Oracle, AgreesWithWorkerKernels) {
  for (uint64_t seed : {1ull, 42ull, 0xffffffffffffffffull})
    for (uint32_t n : {1u, 2u, 7u, 64u}) {
      EXPECT_EQ(oracle::expected(v1::MATMUL, seed, n), kernels::matmul(seed, n));
      EXPECT_EQ(oracle::expected(v1::SORT, seed, n), kernels::sort(seed, n));
      EXPECT_EQ(oracle::expected(v1::JSON_PARSE, seed, n * 50), kernels::json_parse(seed, n * 50));
      EXPECT_EQ(oracle::expected(v1::AGGREGATE, seed, n * 50), kernels::aggregate(seed, n * 50));
    }
}

TEST(Oracle, MatmulPassesFreivaldsAndCorruptionDoesNot) {
  const uint32_t n = 40;
  const auto in = inputs::matmul(9, n);
  auto c = unpack(oracle::expected(v1::MATMUL, 9, n));
  EXPECT_TRUE(oracle::freivalds(in.a, in.b, c, n, 5, 123));
  c[n * 3 + 5] ^= 1;
  EXPECT_FALSE(oracle::freivalds(in.a, in.b, c, n, 5, 123));
}

TEST(Inputs, SequenceIsFixed) {
  Rng r(42);  // changing the generator would silently change every baseline
  EXPECT_EQ(r.next(), 13679457532755275413ull);
  EXPECT_EQ(r.next(), 2949826092126892291ull);
}
