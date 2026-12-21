#pragma once

#include <cstdint>

namespace synsat {

// Give each worker a stable stream without mapping an explicit seed to zero
// (the legacy/unseeded sentinel). Offset in the ring of nonzero uint64_t values.
inline std::uint64_t worker_seed(std::uint64_t seed, std::uint64_t stream) {
  if (seed == 0) return 0;
  const std::uint64_t offset = stream * 0x9e3779b97f4a7c15ULL;
  const std::uint64_t sum = seed + offset;
  return sum < seed ? sum + 1 : sum;
}

}  // namespace synsat
