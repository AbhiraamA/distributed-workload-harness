#pragma once
// The work the reference SUT does. Never linked into the harness: a bug here
// must not be able to hide itself by also appearing in the expected answer.
#include <cstdint>
#include <string>

namespace dwh::kernels {
std::string matmul(uint64_t seed, uint32_t n);
std::string sort(uint64_t seed, uint32_t n);
std::string json_parse(uint64_t seed, uint32_t n);
std::string aggregate(uint64_t seed, uint32_t n);
}  // namespace dwh::kernels
