#pragma once
// Expected answers, computed by different algorithms from the ones in
// workloads/kernels.cpp and before the measured run starts, so validation
// neither shares bugs with the SUT nor competes with it for CPU.
#include <cstdint>
#include <string>
#include <vector>

#include "dwh.pb.h"

namespace dwh::oracle {

std::string expected(v1::Operation op, uint64_t seed, uint32_t size);

// Freivalds' check that a * b == c (mod 2^64), O(n^2) per trial. Used to test
// the oracle itself.
bool freivalds(const std::vector<uint64_t>& a, const std::vector<uint64_t>& b,
               const std::vector<uint64_t>& c, uint32_t n, int trials, uint64_t seed);

}  // namespace dwh::oracle
