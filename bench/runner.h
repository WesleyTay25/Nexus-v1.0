// The timing loops. Clock and Engine are template parameters so the tests can use a fake clock and a fake engine with a known speed

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "bench/workload.h"

namespace Nexus::bench{

    // sends orders without timing them and returns how many events came back
    template<typename Engine>
    std::size_t send_all(Engine &engine, std::span<const InboundOrder> orders){
        std::size_t events = 0;
        for (const InboundOrder &order : orders){
            events += engine.process_order(order).size();
        }
        return events;
    }

    // Does the engine produce exactly the events the reference book produced? Runs before any timing: a fast wrong answer is worthless
    template<typename Engine>
    [[nodiscard]] bool matches_reference(Engine &engine, const Workload &workload){
        std::uint64_t digest = 0;
        std::size_t events = 0;
        const auto check = [&](const std::vector<InboundOrder> &orders) {
            for (const InboundOrder &order : orders){
                for (const matching::Event &event : engine.process_order(order)){
                    digest = matching::digest(digest, event);
                    ++events;
                }
            }
        };
        check(workload.setup);
        check(workload.messages);
        return digest == workload.expected_digest && events == workload.setup_events + workload.timed_events;
    }

    struct BatchResult{
        std::vector<double> samples; // nanoseconds per operation, one per sample
        std::size_t events{0}; // counting them also stops the compiler from removing work whose result nobody uses
    };

    // Typical cost: start the clock, send a whole block, stop the clock, divide
    // The engine must already have processed workload.setup. Each block includes about one reading of the clock: nothing for a block of 1000, up to 6 ns for sweep-1
    template<typename Clock, typename Engine>
    [[nodiscard]] BatchResult time_blocks(Engine &engine, const Workload &workload){
        const Blocks blocks = workload.blocks;
        const std::size_t sample_count = workload.messages.size() / (blocks.size() * blocks.per_sample);
        const double operations = static_cast<double>(blocks.timed * blocks.per_sample) / static_cast<double>(workload.messages_per_operation);
        const double ns_per_tick = Clock::ns_per_tick();

        BatchResult result;
        result.samples.reserve(sample_count); // so nothing is allocated between the samples

        const std::span<const InboundOrder> messages(workload.messages);
        std::size_t next = 0;
        for (std::size_t sample = 0; sample < sample_count; ++sample){
            std::uint64_t ticks = 0;
            for (std::size_t block = 0; block < blocks.per_sample; ++block){
                result.events += send_all(engine, messages.subspan(next, blocks.untimed));
                next += blocks.untimed;

                const std::uint64_t start = Clock::now();
                result.events += send_all(engine, messages.subspan(next, blocks.timed));
                ticks += Clock::now() - start;
                next += blocks.timed;
            }
            result.samples.push_back(static_cast<double>(ticks) * ns_per_tick / operations);
        }
        return result;
    }

    // Slow cases: time every message on its own. Too coarse for typical cost (1 tick = 42 ns), but a pause can't hide in an average
    // Adds the ticks of each timed message to `ticks`, in order. Reserve space first. Returns the number of events
    template<typename Clock, typename Engine>
    std::size_t time_each_message(Engine &engine, const Workload &workload, std::vector<std::uint32_t> &ticks){
        const std::size_t block_size = workload.blocks.size();
        std::size_t events = 0;
        for (std::size_t i = 0; i < workload.messages.size(); ++i){
            if (i % block_size < workload.blocks.untimed){
                events += engine.process_order(workload.messages[i]).size();
                continue;
            }
            const std::uint64_t start = Clock::now();
            events += engine.process_order(workload.messages[i]).size();
            ticks.push_back(static_cast<std::uint32_t>(Clock::now() - start));
        }
        return events;
    }

    // the kind of each timed message, in the same order as the ticks above
    [[nodiscard]] inline std::vector<Kind> timed_kinds(const Workload &workload){
        std::vector<Kind> kinds;
        for (std::size_t i = 0; i < workload.kinds.size(); ++i){
            if (i % workload.blocks.size() >= workload.blocks.untimed) { kinds.push_back(workload.kinds[i]); }
        }
        return kinds;
    }

    // `ticks` holds the same messages several times, one round after another. Take the median time of each message, return the slowest of those
    // A pause caused by our engine hits the same message in every round, so it stays. A pause caused by macOS hits a random message, so it disappears
    [[nodiscard]] inline double slowest_repeatable(const std::vector<std::uint32_t> &ticks, std::size_t messages_per_round){
        const std::size_t rounds = messages_per_round == 0 ? 0 : ticks.size() / messages_per_round;
        std::vector<std::uint32_t> same_message(rounds);
        std::uint32_t slowest = 0;
        for (std::size_t message = 0; rounds > 0 && message < messages_per_round; ++message){
            for (std::size_t round = 0; round < rounds; ++round){
                same_message[round] = ticks[round * messages_per_round + message];
            }
            const auto middle = same_message.begin() + static_cast<std::ptrdiff_t>((rounds - 1) / 2);
            std::nth_element(same_message.begin(), middle, same_message.end());
            slowest = std::max(slowest, *middle);
        }
        return slowest;
    }
}
