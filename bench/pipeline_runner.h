// The timing loops of the pipeline benchmark, for the pipeline and for the bare engine on exactly the same orders
// Clock and Engine are template parameters so the tests can use a fake clock and small books
//   throughput: send everything as fast as possible and look at the total time
//   latency:    send orders on a fixed schedule and look at how long after its planned moment each one is done

#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "bench/runner.h"
#include "bench/streams.h"
#include "core/spin.h"
#include "matching/event_text.h"
#include "pipeline/pipeline.h"

namespace Nexus::bench{

    // ------------------ OUTPUTS: WHAT THE AGGREGATOR HANDS ITS RESULTS TO ------------------------------

    // Counts events and orders, and tells the main thread when the setup and when everything has come out
    // With Latency it also writes down how long each timed order took. Without it, the clock is only read twice
    template<typename Clock, bool Latency>
    class alignas(128) Stopwatch{
        public:
        Stopwatch(std::size_t setup_orders, std::size_t timed_orders) : setup_orders_(setup_orders), all_orders_(setup_orders + timed_orders) {
            assert(setup_orders > 0 && timed_orders > 0);
            if (Latency) { ticks_.resize(timed_orders); } // filled in advance, so nothing is allocated while timing
        }

        // called by the aggregator
        void event(const pipeline::OutboundMessage &, core::SequenceNumber) noexcept { ++events_; }
        void order_done(const pipeline::OutboundMessage &message) noexcept {
            if constexpr (Latency){
                const std::uint64_t now = Clock::now();
                if (message.message_number > setup_orders_) { ticks_[message.message_number - setup_orders_ - 1] = static_cast<std::uint32_t>(now - message.due_time); }
            }
            ++orders_;
            if (orders_ == setup_orders_ || orders_ == all_orders_) [[unlikely]] {
                finished_at_ = Clock::now();
                stage_.fetch_add(1, std::memory_order_release); // everything written above is visible to whoever sees this
            }
        }

        // called by the main thread. After these return, the numbers below may be read
        void wait_for_setup() const noexcept { wait_for(1); }
        void wait_for_everything() const noexcept { wait_for(2); }

        [[nodiscard]] std::uint64_t finished_at() const noexcept { return finished_at_; }
        [[nodiscard]] std::size_t events() const noexcept { return events_; }
        [[nodiscard]] std::vector<std::uint32_t> &ticks() noexcept { return ticks_; }

        private:
        void wait_for(int stage) const noexcept {
            while (stage_.load(std::memory_order_acquire) < stage) { core::spin_pause(); }
        }

        std::size_t setup_orders_;
        std::size_t all_orders_;
        std::size_t orders_{0};
        std::size_t events_{0};
        std::uint64_t finished_at_{0};
        std::vector<std::uint32_t> ticks_;
        alignas(128) std::atomic<int> stage_{0}; // on its own cache line, because the main thread keeps reading it while it waits
    };

    // One hash per symbol over all its events, to compare with the reference book. Too slow to be used while timing
    class DigestOutput{
        public:
        void event(const pipeline::OutboundMessage &message, core::SequenceNumber) {
            auto &digest = digests_[std::bit_cast<std::uint64_t>(message.symbol)];
            digest = matching::digest(digest, message.event);
        }
        void order_done(const pipeline::OutboundMessage &) { ++orders_; }

        [[nodiscard]] bool matches(const Stream &stream) const {
            if (orders_ != stream.setup.size() + stream.messages.size()) { return false; }
            for (std::size_t i = 0; i < stream.symbols.size(); ++i){
                const auto digest = digests_.find(std::bit_cast<std::uint64_t>(stream.symbols[i]));
                if (digest == digests_.end() || digest->second != stream.expected[i].digest) { return false; }
            }
            return digests_.size() == stream.symbols.size();
        }

        private:
        std::unordered_map<std::uint64_t, std::uint64_t> digests_;
        std::size_t orders_{0};
    };

    // Does the pipeline produce exactly what the reference books say? Runs before any timing
    template<typename Engine>
    [[nodiscard]] bool pipeline_matches_reference(const Stream &stream, std::size_t workers){
        DigestOutput output;
        pipeline::Pipeline<Engine, DigestOutput> pipeline(stream.symbols, workers, output);
        for (const InboundOrder &order : stream.setup) { pipeline.dispatch(order, 0); }
        for (const InboundOrder &order : stream.messages) { pipeline.dispatch(order, 0); }
        pipeline.stop();
        return output.matches(stream);
    }

    // 0, 1, 2... in a random order. Each round measures everything in a new order, so no setup always runs first or always after the same one
    // The caller keeps using one Rng, so every round differs but every run of the benchmark uses the same orders
    [[nodiscard]] inline std::vector<std::size_t> shuffled(std::size_t count, support::Rng &rng){
        std::vector<std::size_t> order(count);
        for (std::size_t i = 0; i < count; ++i) { order[i] = i; }
        for (std::size_t left = count; left > 1; --left) { std::swap(order[left - 1], order[rng.below(left)]); }
        return order;
    }

    // ------------------ THROUGHPUT ------------------------------

    struct Throughput{
        double ns_per_order{0};
        bool correct{false}; // the number of events is right
        double dispatcher_waited{0}; // share of the timed orders that found the worker's queue full, 0 to 1
        double workers_waited{0}; // share of the timed events that found the aggregator's queue full
    };

    // the bare engine: one thread, one order after the other
    template<typename Clock, typename Engine>
    [[nodiscard]] Throughput engine_throughput(const Stream &stream){
        Engine engine;
        engine.prepare_symbol(stream.symbols);
        bool correct = send_all(engine, stream.setup) == stream.setup_events();

        const std::uint64_t start = Clock::now();
        const std::size_t events = send_all(engine, stream.messages);
        const std::uint64_t ticks = Clock::now() - start;
        correct = correct && events == stream.timed_events();
        return {.ns_per_order = static_cast<double>(ticks) * Clock::ns_per_tick() / static_cast<double>(stream.messages.size()), .correct = correct};
    }

    // From sending the first order until the last one has come out of the aggregator
    template<typename Clock, typename Engine>
    [[nodiscard]] Throughput pipeline_throughput(const Stream &stream, std::size_t workers){
        Stopwatch<Clock, false> output(stream.setup.size(), stream.messages.size());
        pipeline::Pipeline<Engine, Stopwatch<Clock, false>> pipeline(stream.symbols, workers, output);
        for (const InboundOrder &order : stream.setup) { pipeline.dispatch(order, 0); }
        output.wait_for_setup(); // start with empty queues

        // the setup is sent at full speed too, so it also fills the queues. Those waits must not count
        const auto worker_waits = [&] {
            std::uint64_t waits = 0;
            for (std::size_t i = 0; i < workers; ++i) { waits += pipeline.worker_waits(i); }
            return waits;
        };
        const std::uint64_t setup_dispatcher_waits = pipeline.dispatcher_waits();
        const std::uint64_t setup_worker_waits = worker_waits();

        const std::uint64_t start = Clock::now();
        for (const InboundOrder &order : stream.messages) { pipeline.dispatch(order, start); }
        output.wait_for_everything();
        const std::uint64_t ticks = output.finished_at() - start;
        pipeline.stop();

        return {
            .ns_per_order = static_cast<double>(ticks) * Clock::ns_per_tick() / static_cast<double>(stream.messages.size()),
            .correct = output.events() == stream.setup_events() + stream.timed_events(),
            .dispatcher_waited = static_cast<double>(pipeline.dispatcher_waits() - setup_dispatcher_waits) / static_cast<double>(stream.messages.size()),
            .workers_waited = static_cast<double>(worker_waits() - setup_worker_waits) / static_cast<double>(stream.timed_events()),
        };
    }

    // ------------------ LATENCY ------------------------------

    // When should each order be sent? Order n is due n * interval after the start, no matter how long the orders before it took
    // If one order takes long, the ones behind it are sent late, and that waiting time counts as their latency. Starting the clock when an
    // order is really sent would hide it (coordinated omission)
    struct Schedule{
        std::uint64_t start{0};
        double interval{0}; // ticks. Not a whole number: at 10 million orders per second it is 2.4

        [[nodiscard]] std::uint64_t due(std::size_t n) const noexcept { return start + static_cast<std::uint64_t>(static_cast<double>(n) * interval); }
    };

    struct Latencies{
        std::vector<std::uint32_t> ticks; // one per order, from its due time until it is done
        std::size_t events{0};
        double planned_ticks{0}; // how long the schedule is
        double real_ticks{0}; // how long it really took

        // If orders come faster than they can be handled, the queue grows for as long as the run lasts, and so does the latency
        // The result would then only show how long we kept going. Finishing 0.2% late (plus 100 microseconds, for one interruption) counts as too slow
        [[nodiscard]] bool kept_up(double ns_per_tick) const noexcept { return real_ticks <= planned_ticks * 1.002 + 100'000 / ns_per_tick; }
    };

    template<typename Clock>
    void wait_until(std::uint64_t time) noexcept {
        while (Clock::now() < time) {}
    }

    // the bare engine on a schedule: the same thread waits for the due time, handles the order and reads the clock
    template<typename Clock, typename Engine>
    [[nodiscard]] Latencies engine_latency(Engine &engine, std::span<const InboundOrder> orders, double interval){
        Latencies result{.ticks = std::vector<std::uint32_t>(orders.size()), .planned_ticks = interval * static_cast<double>(orders.size())};
        const Schedule schedule{.start = Clock::now() + 1'000, .interval = interval};
        std::uint64_t now = 0;
        for (std::size_t i = 0; i < orders.size(); ++i){
            const std::uint64_t due = schedule.due(i);
            wait_until<Clock>(due);
            result.events += engine.process_order(orders[i]).size();
            now = Clock::now();
            result.ticks[i] = static_cast<std::uint32_t>(now - due);
        }
        result.real_ticks = static_cast<double>(now - schedule.start);
        return result;
    }

    // the pipeline on the same schedule: this thread sends, the aggregator's thread reads the clock when the order is done
    template<typename Clock, typename Engine>
    [[nodiscard]] Latencies pipeline_latency(const Stream &stream, std::size_t workers, std::size_t order_count, double interval){
        const std::span<const InboundOrder> orders = std::span(stream.messages).first(order_count);
        Stopwatch<Clock, true> output(stream.setup.size(), orders.size());
        pipeline::Pipeline<Engine, Stopwatch<Clock, true>> pipeline(stream.symbols, workers, output);
        for (const InboundOrder &order : stream.setup) { pipeline.dispatch(order, 0); }
        output.wait_for_setup();

        const Schedule schedule{.start = Clock::now() + 1'000, .interval = interval};
        for (std::size_t i = 0; i < orders.size(); ++i){
            const std::uint64_t due = schedule.due(i);
            wait_until<Clock>(due);
            pipeline.dispatch(orders[i], due);
        }
        output.wait_for_everything();
        pipeline.stop();
        return {
            .ticks = std::move(output.ticks()),
            .events = output.events() - stream.setup_events(),
            .planned_ticks = interval * static_cast<double>(orders.size()),
            .real_ticks = static_cast<double>(output.finished_at() - schedule.start),
        };
    }
}
