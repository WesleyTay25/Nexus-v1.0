// The small amount of statistics the benchmark needs

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace Nexus::bench{

    // The middle value. One run that was interrupted can't move it, while an average would move
    [[nodiscard]] inline double median(std::vector<double> values){
        if (values.empty()) { return 0; }
        std::sort(values.begin(), values.end());
        const std::size_t middle = values.size() / 2;
        return values.size() % 2 == 1 ? values[middle] : (values[middle - 1] + values[middle]) / 2;
    }

    // p99 means: 99% of the values are this small or smaller. The list must be sorted already
    // Rounded up to a value that was really measured, we never invent one between two measurements
    template<typename T>
    [[nodiscard]] T percentile(const std::vector<T> &sorted, double percent){
        if (sorted.empty()) { return T{}; }
        // the tiny subtraction stops 99.9% of 1000 = 999.0000001 from being rounded up to 1000
        const auto rank = static_cast<std::size_t>(std::ceil(percent / 100.0 * static_cast<double>(sorted.size()) - 1e-6));
        return sorted[std::clamp<std::size_t>(rank, 1, sorted.size()) - 1];
    }

    struct Range{
        double low{0};
        double high{0};
    };

    // Which range very likely contains the true median?
    // Each round lands above or below the true median like a coin flip, so we can count how unlikely a lopsided result is
    // With 15 rounds: the 4th smallest to the 4th largest contains the true median about 96% of the time
    // With fewer than 6 rounds 95% is impossible, so we return the smallest and the largest
    [[nodiscard]] inline Range median_range(std::vector<double> values){
        if (values.empty()) { return {}; }
        std::sort(values.begin(), values.end());

        const std::size_t n = values.size();
        double ways = 1; // ways to get exactly `skip` heads in n flips
        double tail = std::pow(0.5, static_cast<double>(n)); // chance of at most `skip` heads
        std::size_t skip = 0; // how many values we may drop from each end
        while (skip + 1 < n / 2){
            ways = ways * static_cast<double>(n - skip) / static_cast<double>(skip + 1);
            const double next = tail + ways * std::pow(0.5, static_cast<double>(n));
            if (2 * next > 0.05) { break; }
            tail = next;
            ++skip;
        }
        return {.low = values[skip], .high = values[n - 1 - skip]};
    }
}
