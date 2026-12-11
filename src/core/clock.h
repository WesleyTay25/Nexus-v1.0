// We need a wall clock that is monotonic, a normal clock can go backwards such as admin changing system time or NTP synching
// Timestamp wouldnt work as it measures elapsed time which is non deterministic, we need a monotonic clock that measures elapsed time in a deterministic manner

#pragma once

#include <chrono>
#include "core/types.h"

namespace Nexus::core{
    // used by sequencer and matching engine and general business logic
    class LogicalClock{ 
        public:
        [[nodiscard]] TimeStamp next() noexcept {
            return ++current_;
        };
        
        [[nodiscard]] TimeStamp now() const noexcept {
            return current_;
        };

        void reset() noexcept {
            current_ = 0;
        };

        private:
        TimeStamp current_{0};

    };

    // Used by TCP gateway heartbeat supervisor and journal flush policy

    [[nodiscard]] inline TimeStamp steady_timestamp_now() noexcept {
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        return static_cast<TimeStamp>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
    };
    
    [[nodiscard]] inline TimeStamp now_ns() noexcept {
        return steady_timestamp_now();
    };
};