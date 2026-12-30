#pragma once

#include <cstdint>
#include <limits>
#include <random>

namespace drex::controller {

// An old Agent can outlive the in-memory Controller. Start each new sequence
// in an independent range, leaving at least half the space for increments.
inline std::uint64_t NewSequenceBase() {
    std::random_device random;
    std::uniform_int_distribution<std::uint64_t> distribution(
        1, std::numeric_limits<std::uint64_t>::max() / 2);
    return distribution(random);
}

} // namespace drex::controller
