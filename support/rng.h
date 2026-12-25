#pragma once

#include <cstdint>

namespace Nexus::support {

    // splitmix64. The standard library's distributions give different numbers on
    // GCC and Apple's library, so the same seed would build different workloads.
    // This gives the same sequence everywhere.
    class Rng {
        public:
        explicit Rng(std::uint64_t seed) noexcept : state_(seed) {}

        // the next random 64-bit number, everything below is built from it
        std::uint64_t next() noexcept {
            std::uint64_t z = (state_ += 0x9E3779B97F4A7C15ULL);
            z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
            z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
            return z ^ (z >> 31U);
        }

        // Uniform in [0, bound). Bias is negligible for the small bounds used here.
        std::uint64_t below(std::uint64_t bound) noexcept { return next() % bound; }

        // uniform in [low, high], both ends included
        std::uint64_t between(std::uint64_t low, std::uint64_t high) noexcept {
            return low + below(high - low + 1U);
        }

        // true about `chance` times in 100
        bool percent(unsigned chance) noexcept { return below(100U) < chance; }

        // Uniform in (0, 1].
        double unit() noexcept { return static_cast<double>((next() >> 11U) + 1U) * 0x1.0p-53; }

        private:
        std::uint64_t state_;
    };

} // namespace Nexus::support
