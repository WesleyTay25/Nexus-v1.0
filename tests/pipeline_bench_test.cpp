// Tests for the pipeline benchmark: are its inputs what they claim to be, and does it measure the right thing?

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "bench/clock.h"
#include "bench/pipeline_report.h"
#include "bench/pipeline_runner.h"
#include "bench/streams.h"
#include "support/rng.h"

using namespace Nexus;
using namespace Nexus::bench;

namespace {

    // small books, so the tests don't need gigabytes
    using Engine = matching::MatchingEngine<8'192, 512, 65'536, 8'192, 1'024>;

    // Time only moves when we say so. Reading it costs 2 ticks
    struct FakeClock{
        static inline std::uint64_t time = 0;
        static std::uint64_t now() noexcept { return time += 2; }
        static double ns_per_tick() noexcept { return 1; }
    };

    // Every order takes 7 ticks, only order `slow_id` takes 500
    struct FakeEngine{
        core::OrderId slow_id{0};
        std::array<matching::Event, 1> event{};
        std::span<const matching::Event> process_order(const InboundOrder &order){
            FakeClock::time += order.order_id == slow_id ? 500 : 7;
            return event;
        }
    };

    // 2 symbols, the first twice as busy. Building it takes a moment, so all tests share one
    const Stream &small_stream(){
        static const Stream stream = make_stream("small", "", {4'000, 2'000}, 200, 20);
        return stream;
    }

    // Mixing must not lose, repeat or reorder the orders of one list, and must spread the lists over the whole stream
    TEST(StreamTest, InterleaveKeepsTheOrderOfEachList) {
        std::vector<InboundOrder> first(3'000);
        std::vector<InboundOrder> second(1'000);
        for (std::size_t i = 0; i < first.size(); ++i) { first[i] = {.symbol = core::make_symbol("A"), .order_id = i}; }
        for (std::size_t i = 0; i < second.size(); ++i) { second[i] = {.symbol = core::make_symbol("B"), .order_id = i}; }
        support::Rng rng(1);
        const auto mixed = interleave({&first, &second}, rng);

        ASSERT_EQ(mixed.size(), 4'000U);
        std::map<core::Symbol, core::OrderId, core::SymbolLess> next;
        for (std::size_t i = 0; i < mixed.size(); ++i) {
            ASSERT_EQ(mixed[i].order_id, next[mixed[i].symbol]++);
            if (i == 1'999) { EXPECT_NEAR(static_cast<double>(next[core::make_symbol("B")]), 500, 60); } // half of them in the first half
        }
        EXPECT_EQ(next[core::make_symbol("A")], 3'000U);
        EXPECT_EQ(next[core::make_symbol("B")], 1'000U);
    }

    // Each symbol gets the share we asked for, and the same input is built every time
    TEST(StreamTest, SymbolsAreAsBusyAsPromised) {
        const Stream &stream = small_stream();
        const auto count = [&](std::size_t symbol) {
            return std::count_if(stream.messages.begin(), stream.messages.end(), [&](const InboundOrder &o) { return o.symbol == stream.symbols[symbol]; });
        };
        EXPECT_NEAR(static_cast<double>(count(0)), 4'000, 20); // a price move adds a few cancels at once, so it can end slightly above
        EXPECT_NEAR(static_cast<double>(count(1)), 2'000, 20);
        const Stream again = make_stream("small", "", {4'000, 2'000}, 200, 20);
        EXPECT_EQ(again.hash, stream.hash);
        EXPECT_EQ(again.expected[0].digest, stream.expected[0].digest);
        EXPECT_NE(stream.expected[0].digest, stream.expected[1].digest); // the symbols don't all do the same thing
    }

    // The check before timing accepts the real pipeline, and notices one changed quantity
    TEST(PipelineBenchTest, CheckNoticesAWrongAnswer) {
        Stream stream = small_stream();
        EXPECT_TRUE(pipeline_matches_reference<Engine>(stream, 1));
        EXPECT_TRUE(pipeline_matches_reference<Engine>(stream, 2));
        const auto order = std::find_if(stream.messages.begin(), stream.messages.end(), [](const InboundOrder &o) { return o.action == RequestAction::ADD; });
        order->quantity += 1;
        EXPECT_FALSE(pipeline_matches_reference<Engine>(stream, 2));
    }

    // Engine and pipeline both handle the whole stream, and one worker's share contains only its own symbol
    TEST(PipelineBenchTest, ThroughputCountsEveryEvent) {
        const Stream &stream = small_stream();
        EXPECT_TRUE((engine_throughput<TickClock, Engine>(stream).correct));
        for (const std::size_t workers : {1U, 2U}) {
            const Throughput result = pipeline_throughput<TickClock, Engine>(stream, workers);
            EXPECT_TRUE(result.correct);
            EXPECT_GT(result.ns_per_order, 0);
        }
        const Stream share = share_of_worker(stream, 1, 2);
        EXPECT_EQ(share.symbols, std::vector<core::Symbol>{stream.symbols[1]});
        EXPECT_TRUE((engine_throughput<TickClock, Engine>(share).correct));
        EXPECT_NE(share.hash, stream.hash); // other orders, so the two results must not look comparable
        EXPECT_NE(share.hash, share_of_worker(stream, 0, 2).hash);
    }

    // The setup is sent at full speed and fills the queues, but only the timed orders may count as waiting
    // Here just one order is timed. It finds empty queues, so nobody waited
    TEST(PipelineBenchTest, WaitsDuringTheSetupAreNotCounted) {
        Stream stream = small_stream();
        stream.messages.resize(1);
        const Throughput result = pipeline_throughput<TickClock, Engine>(stream, 1);
        EXPECT_EQ(result.dispatcher_waited, 0);
        EXPECT_EQ(result.workers_waited, 0);
    }

    // Every round measures everything exactly once, in a new order, and every setup gets its turn to go first. The same seed gives the same orders again
    TEST(PipelineBenchTest, EveryRoundHasItsOwnOrder) {
        support::Rng rng(1);
        support::Rng same_seed(1);
        std::vector<std::size_t> previous;
        std::array<int, 4> times_first{};
        for (int round = 0; round < 100; ++round) {
            const auto order = shuffled(28, rng);
            EXPECT_EQ(order, shuffled(28, same_seed));
            EXPECT_NE(order, previous);
            previous = order;
            ++times_first[*std::find_if(order.begin(), order.end(), [](std::size_t i) { return i < 4; })];
            auto sorted = order;
            std::sort(sorted.begin(), sorted.end());
            for (std::size_t i = 0; i < 28; ++i) { ASSERT_EQ(sorted[i], i); }
        }
        for (const int times : times_first) { EXPECT_NEAR(times, 25, 15); }
    }

    // One order is due every 100 ticks and takes about 10. Order 5 takes 500, so the orders behind it start late
    // Their waiting time must show up in their latency, and shrink again as the engine catches up. Hiding it would be coordinated omission
    TEST(PipelineBenchTest, ASlowOrderDelaysTheOnesBehindIt) {
        std::vector<InboundOrder> orders(20);
        for (std::size_t i = 0; i < orders.size(); ++i) { orders[i].order_id = i; }
        FakeEngine engine{.slow_id = 5};
        const Latencies result = engine_latency<FakeClock>(engine, orders, 100);

        ASSERT_EQ(result.ticks.size(), 20U);
        EXPECT_EQ(result.events, 20U);
        for (const std::size_t normal : {0U, 4U, 11U, 19U}) { EXPECT_NEAR(result.ticks[normal], 10, 2) << normal; }
        EXPECT_NEAR(result.ticks[5], 503, 2);
        EXPECT_NEAR(result.ticks[6], 414, 3); // due 100 later, so 100 less waiting, plus its own 11
        EXPECT_NEAR(result.ticks[7], 325, 4);
        EXPECT_NEAR(result.ticks[8], 236, 5);
    }

    // The aggregator's side: latency is the time from the due time to the clock when the order is done. Setup orders are not recorded
    TEST(PipelineBenchTest, StopwatchMeasuresFromTheDueTime) {
        Stopwatch<FakeClock, true> output(1, 2); // 1 setup order, 2 timed ones
        FakeClock::time = 1'000;
        output.order_done({.message_number = 1, .due_time = 0});
        output.wait_for_setup(); // returns immediately, otherwise this test hangs
        FakeClock::time = 2'000;
        output.order_done({.message_number = 3, .due_time = 1'900}); // orders may finish in a different order with several workers
        output.order_done({.message_number = 2, .due_time = 1'500});
        output.wait_for_everything();
        EXPECT_EQ(output.ticks(), (std::vector<std::uint32_t>{504, 102})); // each reading of the clock costs 2
    }

    // On real threads: every order gets a latency, and the pipeline causes as many events as the bare engine
    TEST(PipelineBenchTest, PipelineLatencyCoversEveryOrder) {
        const Stream &stream = small_stream();
        const std::size_t orders = stream.messages.size() / 2;
        const double interval = 1'000 / TickClock::ns_per_tick(); // one per microsecond
        Engine engine;
        engine.prepare_symbol(stream.symbols);
        send_all(engine, stream.setup);
        const Latencies bare = engine_latency<TickClock>(engine, std::span(stream.messages).first(orders), interval);
        const Latencies pipeline = pipeline_latency<TickClock, Engine>(stream, 2, orders, interval);
        EXPECT_EQ(pipeline.ticks.size(), orders);
        EXPECT_EQ(pipeline.events, bare.events);
        EXPECT_EQ(std::count(pipeline.ticks.begin(), pipeline.ticks.end(), 0U), 0); // two queues always take longer than one 42 ns tick
        EXPECT_GE(pipeline.real_ticks, pipeline.planned_ticks * 0.99); // the schedule was followed, not rushed
    }

    // 1 second planned: finishing 1 ms late is fine, 5 ms late means the queue was growing
    TEST(PipelineBenchTest, FallingBehindIsNoticed) {
        EXPECT_TRUE((Latencies{.planned_ticks = 1e9, .real_ticks = 1.001e9}.kept_up(1)));
        EXPECT_FALSE((Latencies{.planned_ticks = 1e9, .real_ticks = 1.005e9}.kept_up(1)));
    }

    // The title sits in the middle, and every title makes a line of the same width
    TEST(PipelineReportTest, BannersAreEquallyWide) {
        EXPECT_EQ(banner("ENGINE"), std::string(40, '-') + " ENGINE " + std::string(41, '-') + "\n");
        EXPECT_EQ(banner("DETAILS").size(), banner("ENGINE").size());
    }

    // One bad round is fine, more is unstable, and half or fewer good rounds is overloaded
    TEST(PipelineReportTest, VerdictNeedsAllButOneRound) {
        EXPECT_EQ(verdict(15, 15), Verdict::GOOD);
        EXPECT_EQ(verdict(14, 15), Verdict::GOOD);
        EXPECT_EQ(verdict(13, 15), Verdict::UNSTABLE);
        EXPECT_EQ(verdict(8, 15), Verdict::UNSTABLE);
        EXPECT_EQ(verdict(7, 15), Verdict::OVERLOADED);
        EXPECT_EQ(verdict(2, 3), Verdict::GOOD); // --quick
        EXPECT_EQ(verdict(1, 3), Verdict::OVERLOADED);
        EXPECT_EQ(verdict(2, 4), Verdict::OVERLOADED); // exactly half
    }

    // 100 ns per order is 10 million per second, and 40 ns is 2.5 times as fast. The fastest of all inputs gets 30 blocks, everything else is relative to that
    TEST(PipelineReportTest, TablesShowTheRightNumbers) {
        const std::vector<ThroughputGroup> groups{
            {"BALANCED", "8 symbols", {{.workers = 0, .ns_per_order = 100, .range = {80, 125}}, {.workers = 2, .ns_per_order = 40, .range = {40, 50}, .dispatcher_waited = 0.5, .workers_waited = 0.125}}},
            {"SINGLE", "1 symbol", {{.workers = 0, .ns_per_order = 20, .range = {20, 20}}, {.workers = 1, .ns_per_order = 10'000, .range = {10'000, 10'000}}}}};
        EXPECT_EQ(throughput_chart(groups),
            "THROUGHPUT    million orders per second, longer is better\n\n"
            "  BALANCED    8 symbols\n"
            "    bare engine  ██████                          10.0 M    1.00x\n"
            "      2 workers  ███████████████                 25.0 M    2.50x\n\n"
            "  SINGLE    1 symbol\n"
            "    bare engine  ██████████████████████████████  50.0 M    1.00x\n"
            "       1 worker  █                                0.1 M    0.00x\n\n"); // never an empty bar
        EXPECT_EQ(throughput_details({groups.front()}),
            "THROUGHPUT    range of the rounds in million orders per second, and how often a queue was full\n\n"
            "  BALANCED\n"
            "                          range    dispatcher waited    workers waited\n"
            "    bare engine      8.0 - 12.5                    -                 -\n"
            "      2 workers     20.0 - 25.0                50.0%             12.5%\n\n");

        const LatencyResults latency{.setups = {0, 1}, .rates = {0.5e6, 10e6}, .rounds = 15,
            .cells = {{{.rounds_kept_up = 15, .p50 = 167, .p99 = 958, .p999 = 7'000}, {.rounds_kept_up = 14, .p50 = 417, .p99 = 1'250, .p999 = 6'500}},
                      {{.rounds_kept_up = 7, .p50 = 9, .p99 = 9, .p999 = 9}, {.rounds_kept_up = 11, .p50 = 9, .p99 = 9, .p999 = 9}}}};
        EXPECT_EQ(latency_table(latency),
            "LATENCY    typical / p99 in ns, balanced input, shorter is better\n\n"
            "   orders/s      bare engine         1 worker\n"
            "      0.5 M        167 / 958      417 / 1,250\n"
            "     10.0 M       overloaded   unstable 11/15\n\n"
            "  A round keeps up if its last order is done on time. At most 0.2% + 100 microseconds late is still on time\n"
            "  overloaded: only 7 or fewer of the 15 rounds kept up. Orders arrive faster than this setup can handle them\n"
            "  unstable 11/15: only 11 of the 15 rounds kept up, so there is no reliable number. At least 14 are needed\n\n");
        EXPECT_EQ(latency_details(latency),
            "P99.9    1 in 1,000 orders is slower than this, in ns\n\n"
            "   orders/s      bare engine         1 worker\n"
            "      0.5 M            7,000            6,500\n"
            "     10.0 M       overloaded   unstable 11/15\n\n"
            "KEPT UP    in how many rounds the orders were handled as fast as they arrived\n\n"
            "   orders/s      bare engine         1 worker\n"
            "      0.5 M            15/15            14/15\n"
            "     10.0 M             7/15            11/15\n\n");
    }

    // Every line of the summary is worked out from the results. Also when the pipeline loses, or when something wasn't measured
    TEST(PipelineReportTest, SummaryFollowsTheResults) {
        ThroughputGroup balanced{"BALANCED", "", {{.workers = 0, .ns_per_order = 100}, {.workers = 1, .ns_per_order = 200}, {.workers = 4, .ns_per_order = 50}}};
        LatencyResults latency{.setups = {0, 1}, .rates = {0.5e6, 1e6, 4e6}, .rounds = 15,
            .cells = {{{.rounds_kept_up = 15, .p50 = 100, .p99 = 800}, {.rounds_kept_up = 15, .p50 = 300, .p99 = 900}},
                      {{.rounds_kept_up = 15, .p50 = 125, .p99 = 800}, {.rounds_kept_up = 15, .p50 = 375, .p99 = 900}},
                      {{.rounds_kept_up = 15, .p50 = 208, .p99 = 3'000}, {.rounds_kept_up = 15, .p50 = 417, .p99 = 1'000}}}};
        EXPECT_EQ(pipeline_summary(&balanced, latency),
            "SUMMARY\n"
            "  Highest throughput     20.0 M orders/s with 4 workers, 2.00x the bare engine (balanced input)\n"
            "  Cost of the pipeline   +250 ns on a typical order (1 worker, 1 M orders/s)\n"
            "  Pipeline has lower p99 from 4.0 M orders/s (of the rates tested)\n\n");

        balanced.rows[2].ns_per_order = 150;
        latency.cells[1][1].rounds_kept_up = 13;
        latency.cells[2][1].rounds_kept_up = 13; // it would have won, but this number isn't reliable
        EXPECT_EQ(pipeline_summary(&balanced, latency),
            "SUMMARY\n"
            "  Highest throughput     10.0 M orders/s with the bare engine, the pipeline is never faster (balanced input)\n"
            "  Cost of the pipeline   unknown, a setup did not keep up (1 worker, 1 M orders/s)\n"
            "  Pipeline has lower p99 at no tested rate\n\n");
        EXPECT_EQ(pipeline_summary(nullptr, {}), "SUMMARY\n\n");
    }

    // "from 1 M" means: also at every higher rate. A win at a low rate doesn't count if the bare engine wins again later
    TEST(PipelineReportTest, PipelineMustKeepWinning) {
        const LatencyCell fast{.rounds_kept_up = 15, .p99 = 100};
        const LatencyCell slow{.rounds_kept_up = 15, .p99 = 200};
        const LatencyCell overloaded{.rounds_kept_up = 0, .p99 = 50};
        const auto from = [](std::vector<std::vector<LatencyCell>> cells) {
            return pipeline_wins_from({.setups = {0, 1, 2}, .rates = {1e6, 2e6, 3e6}, .cells = std::move(cells), .rounds = 15});
        };
        EXPECT_EQ(from({{fast, slow, slow}, {slow, slow, fast}, {overloaded, overloaded, slow}}), 2e6); // any number of workers may win
        EXPECT_EQ(from({{slow, fast, fast}, {fast, slow, slow}, {slow, fast, slow}}), 3e6); // the bare engine wins at 2 M
        EXPECT_EQ(from({{slow, slow, fast}, {overloaded, overloaded, slow}, {overloaded, overloaded, overloaded}}), 1e6); // nobody wins at 3 M
        EXPECT_EQ(from({{fast, slow, slow}, {slow, slow, slow}, {slow, slow, slow}}), 0); // equal is not lower
    }

} // namespace
