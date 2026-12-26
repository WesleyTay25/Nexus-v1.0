// The stopwatch for the benchmark
// We count in raw clock ticks while timing and convert to nanoseconds afterwards, so no conversion work ends up in the results

#pragma once

#include <algorithm>
#include <cstdint>

#if defined(__APPLE__)
#include <mach/mach_time.h>
#else
#include <chrono>
#endif

namespace Nexus::bench{

    // Same clock that steady_clock uses on a Mac, but cheaper to read (about 8 ns instead of 13-19 ns)
    // On an M4 one tick is 41.67 ns, so a single 30 ns operation shows up as 0 or 1 tick. That is why we time many at once
    struct TickClock{
        [[nodiscard]] static std::uint64_t now() noexcept {
#if defined(__APPLE__)
            return mach_absolute_time();
#else
            return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
        }

        [[nodiscard]] static double ns_per_tick() noexcept {
#if defined(__APPLE__)
            mach_timebase_info_data_t info{};
            mach_timebase_info(&info);
            return static_cast<double>(info.numer) / static_cast<double>(info.denom);
#else
            return 1.0;
#endif
        }
    };

    // How long one reading of the clock takes, in ticks. Only shown in the report, never subtracted from a result:
    // the CPU overlaps a reading with the work around it, and subtracting the full cost made sweep-1 come out about 15 ns too short per add + sweep
    // Many readings are timed together because one is shorter than a tick. The fastest of 50 tries is the one nothing interrupted
    template<typename Clock>
    [[nodiscard]] double clock_cost_ticks(){
        constexpr int READINGS = 10'000;
        double best = 1e18;
        for (int attempt = 0; attempt < 50; ++attempt){
            const std::uint64_t start = Clock::now();
            std::uint64_t end = start;
            for (int i = 0; i < READINGS; ++i){
                end = Clock::now();
            }
            best = std::min(best, static_cast<double>(end - start) / READINGS);
        }
        return best;
    }

    struct Noise{
        std::uint64_t longest_gap{0}; // ticks
        double lost_share{0}; // part of the time the Mac was busy with something else, 0 to 1
    };

    // How much does the machine disturb us? Do nothing except read the clock. Two readings should be 0 or 1 tick apart,
    // so a gap above 1 microsecond means macOS took the core away for a moment. No result can be more precise than this
    template<typename Clock>
    [[nodiscard]] Noise measure_noise(double seconds){
        const double ns_per_tick = Clock::ns_per_tick();
        const auto duration = static_cast<std::uint64_t>(seconds * 1e9 / ns_per_tick);
        const auto threshold = static_cast<std::uint64_t>(1'000.0 / ns_per_tick);

        Noise noise;
        std::uint64_t lost = 0;
        const std::uint64_t start = Clock::now();
        std::uint64_t previous = start;
        while (previous - start < duration){
            const std::uint64_t now = Clock::now();
            const std::uint64_t gap = now - previous;
            noise.longest_gap = std::max(noise.longest_gap, gap);
            if (gap > threshold) { lost += gap; }
            previous = now;
        }
        noise.lost_share = static_cast<double>(lost) / static_cast<double>(previous - start);
        return noise;
    }
}
