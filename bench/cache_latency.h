// How long does one read from memory take, depending on where the data is? The difference between two places is the miss penalty
// Only needs a clock, so it works without special permission

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <numeric>
#include <utility>
#include <vector>

#include "support/rng.h"

namespace Nexus::bench{

    // One cache line (128 bytes on Apple Silicon) holding only the position of the next line to read
    // It is a byte offset and not a pointer, because Apple's CPUs look for pointers in the data they load and fetch those early, which would hide the misses
    struct alignas(128) ChainLine{
        std::uint64_t next{0};
    };

    // A chain that visits every line exactly once in random order and then starts again
    // Random, so the CPU can't guess the next line. A chain, so it can't start a read before the previous one has finished
    class MemoryChain{
        public:
        explicit MemoryChain(std::size_t bytes) : lines_(std::make_unique<ChainLine[]>(bytes / sizeof(ChainLine))) {
            const std::size_t count = bytes / sizeof(ChainLine);
            std::vector<std::uint32_t> order(count);
            std::iota(order.begin(), order.end(), 0U);
            support::Rng rng(1);
            for (std::size_t i = count - 1; i > 0; --i) { std::swap(order[i], order[rng.below(i + 1)]); } // shuffle
            for (std::size_t i = 0; i < count; ++i) { lines_[order[i]].next = order[(i + 1) % count] * sizeof(ChainLine); }
        }

        // reads `steps` lines, continuing where the last walk stopped
        void walk(std::size_t steps) noexcept {
            const char *base = reinterpret_cast<const char *>(lines_.get());
            std::uint64_t position = position_;
            for (std::size_t i = 0; i < steps; ++i){
                position = reinterpret_cast<const ChainLine *>(base + position)->next;
            }
            position_ = position; // keeping the result stops the compiler from removing the loop
        }

        [[nodiscard]] std::uint64_t position() const noexcept { return position_; }

        private:
        std::unique_ptr<ChainLine[]> lines_;
        volatile std::uint64_t position_{0};
    };

    struct CacheLatency{ // nanoseconds for one read
        double l1{0};
        double l2{0};
        double memory{0};
    };

    // sizes that fit in the 128 KB L1 cache, only in the 16 MB L2 cache, and in neither
    inline constexpr std::array<std::size_t, 3> CHAIN_BYTES{64U << 10U, 4U << 20U, 256U << 20U};

    template<typename Clock>
    [[nodiscard]] double read_latency_ns(std::size_t bytes){
        constexpr std::size_t STEPS = 200'000;
        MemoryChain chain(bytes);
        chain.walk(std::min<std::size_t>(2 * bytes / sizeof(ChainLine), 1'000'000)); // bring it into the cache it belongs in
        double best = 1e18; // the fastest of 7 tries is the one nothing interrupted
        for (int attempt = 0; attempt < 7; ++attempt){
            const std::uint64_t start = Clock::now();
            chain.walk(STEPS);
            best = std::min(best, static_cast<double>(Clock::now() - start));
        }
        return best * Clock::ns_per_tick() / static_cast<double>(STEPS);
    }

    template<typename Clock>
    [[nodiscard]] CacheLatency measure_cache_latency(){
        return {.l1 = read_latency_ns<Clock>(CHAIN_BYTES[0]), .l2 = read_latency_ns<Clock>(CHAIN_BYTES[1]), .memory = read_latency_ns<Clock>(CHAIN_BYTES[2])};
    }
}
