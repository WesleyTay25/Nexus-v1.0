// Tests for the benchmark itself: a measuring tool that is wrong is worse than none
// The timing loops run with a fake clock and a fake engine, so the right answer is known exactly

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <set>
#include <span>
#include <vector>

#include "bench/cache_latency.h"
#include "bench/clock.h"
#include "bench/runner.h"
#include "bench/scenarios.h"
#include "bench/stats.h"
#include "bench/summary.h"

using namespace Nexus;
using namespace Nexus::bench;

namespace {

    // Time only moves when we say so. Reading it costs 2 ticks, and 1 tick is 10 ns
    struct FakeClock{
        static inline std::uint64_t time = 0;
        static std::uint64_t now() noexcept { return time += 2; }
        static double ns_per_tick() noexcept { return 10; }
    };

    // Every order takes 7 ticks and gives one event. A cancel of order `slow_id` takes 500
    struct FakeEngine{
        core::OrderId slow_id{0};
        std::array<matching::Event, 1> event{};
        std::span<const matching::Event> process_order(const InboundOrder &order){
            FakeClock::time += order.action == RequestAction::CANCEL && order.order_id == slow_id ? 500 : 7;
            return event;
        }
    };

    // The engine the program measures, 300 MB per book, so it lives on the heap
    std::unique_ptr<matching::MatchingEngine<>> real_engine(const Workload &workload){
        auto engine = std::make_unique<matching::MatchingEngine<>>();
        engine->prepare_symbol({&workload.messages.front().symbol, 1});
        return engine;
    }

    // Middle value of an odd list, average of the two middle ones of an even list
    TEST(BenchStatsTest, MedianIsTheMiddleValue) {
        EXPECT_EQ(median({5, 1, 100}), 5);
        EXPECT_EQ(median({4, 1, 100, 2}), 3);
        EXPECT_EQ(median({}), 0);
    }

    // For the numbers 1 to 1000, p99 must be 990 and p99.9 must be 999
    TEST(BenchStatsTest, PercentileOfKnownNumbers) {
        std::vector<int> values(1'000);
        for (int i = 0; i < 1'000; ++i) { values[static_cast<std::size_t>(i)] = i + 1; }
        EXPECT_EQ(percentile(values, 50), 500);
        EXPECT_EQ(percentile(values, 99), 990);
        EXPECT_EQ(percentile(values, 99.9), 999);
        EXPECT_EQ(percentile(values, 100), 1'000);
        EXPECT_EQ(percentile(std::vector<int>{7}, 99), 7);
    }

    // 15 rounds must give the 4th and the 12th value. With 3 rounds we can only give the lowest and the highest
    TEST(BenchStatsTest, RangeForFifteenRoundsIsFourthToTwelfth) {
        const Range many = median_range({15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1});
        EXPECT_EQ(many.low, 4);
        EXPECT_EQ(many.high, 12);
        const Range few = median_range({3, 1, 2});
        EXPECT_EQ(few.low, 1);
        EXPECT_EQ(few.high, 3);
    }

    // The fake clock costs exactly 2 ticks per reading, and nothing ever interrupts it
    TEST(BenchClockTest, MeasuresItsOwnCost) {
        EXPECT_DOUBLE_EQ(clock_cost_ticks<FakeClock>(), 2);
        const Noise noise = measure_noise<FakeClock>(0.0001);
        EXPECT_EQ(noise.longest_gap, 2U);
        EXPECT_EQ(noise.lost_share, 0);
    }

    // 10 messages of 7 ticks plus one reading of the clock (2 ticks) = 72 ticks = 720 ns for 5 pairs, so 144 ns per add + cancel in every sample
    TEST(BenchRunnerTest, BlocksReportTheExactCostPerOperation) {
        WorkloadBuilder builder("test", "add + cancel", 2);
        builder.start_timing({.timed = 10});
        for (int i = 0; i < 20; ++i) { builder.cancel(builder.add(core::Side::BUY, 100, 1)); }
        const Workload workload = builder.finish();

        FakeEngine engine;
        const BatchResult result = time_blocks<FakeClock>(engine, workload);
        ASSERT_EQ(result.samples.size(), 4U);
        for (const double sample : result.samples) { EXPECT_DOUBLE_EQ(sample, 144); }
        EXPECT_EQ(result.events, 40U);
    }

    // Three untimed messages before every timed one: only the timed one may count, in both loops (7 ticks + one reading of the clock = 9)
    TEST(BenchRunnerTest, UntimedMessagesAreSentButNotCounted) {
        WorkloadBuilder builder("test", "sweep", 1);
        builder.start_timing({.untimed = 3, .timed = 1, .per_sample = 5});
        for (int i = 0; i < 10; ++i){
            for (int level = 1; level <= 3; ++level) { builder.add(core::Side::SELL, 100 + level, 1); }
            builder.add(core::Side::BUY, 103, 3);
        }
        const Workload workload = builder.finish();

        FakeEngine engine;
        const BatchResult result = time_blocks<FakeClock>(engine, workload);
        ASSERT_EQ(result.samples.size(), 2U);
        for (const double sample : result.samples) { EXPECT_DOUBLE_EQ(sample, 90); }
        EXPECT_EQ(result.events, 40U); // the untimed ones were still sent

        std::vector<std::uint32_t> ticks;
        EXPECT_EQ(time_each_message<FakeClock>(engine, workload, ticks), 40U);
        EXPECT_EQ(ticks, std::vector<std::uint32_t>(10, 9));
        EXPECT_EQ(timed_kinds(workload), std::vector<Kind>(10, Kind::TRADE));
    }

    // One slow message between fast ones must show up at its own position
    TEST(BenchRunnerTest, ASlowMessageIsNotHidden) {
        WorkloadBuilder builder("test", "add + cancel", 2);
        builder.start_timing({.timed = 10});
        for (int i = 0; i < 20; ++i) { builder.cancel(builder.add(core::Side::BUY, 100, 1)); }
        const Workload workload = builder.finish();

        FakeEngine engine{.slow_id = 5};
        std::vector<std::uint32_t> ticks;
        time_each_message<FakeClock>(engine, workload, ticks);
        ASSERT_EQ(ticks.size(), 40U);
        for (std::size_t i = 0; i < ticks.size(); ++i) { EXPECT_EQ(ticks[i], i == 9 ? 502U : 9U); } // order 5 is cancelled by the 10th message
    }

    // Three rounds of four messages. Message 2 is slow every time (our engine), message 0 only once (macOS). Only the first kind may be reported
    TEST(BenchRunnerTest, RepeatableIgnoresOneOffInterruptions) {
        const std::vector<std::uint32_t> ticks{
            900, 1, 50, 1,
            1, 1, 52, 1,
            1, 1, 51, 1};
        EXPECT_EQ(slowest_repeatable(ticks, 4), 51);
    }

    // The same function must always build the same input. Another scenario must have another hash
    TEST(BenchWorkloadTest, SameInputEveryTime) {
        const Workload first = make_mixed(500, 2'000);
        const Workload second = make_mixed(500, 2'000);
        EXPECT_EQ(first.hash, second.hash);
        EXPECT_EQ(first.expected_digest, second.expected_digest);
        EXPECT_NE(first.hash, make_mixed(501, 2'000).hash);
    }

    // The real engine passes the check, and changing the quantity of one order makes it fail
    TEST(BenchWorkloadTest, CheckNoticesAWrongAnswer) {
        Workload workload = make_mixed(500, 2'000);
        EXPECT_TRUE(matches_reference(*real_engine(workload), workload));
        const auto order = std::find_if(workload.messages.begin(), workload.messages.end(), [](const InboundOrder &o) { return o.action == RequestAction::ADD; });
        order->quantity += 1;
        EXPECT_FALSE(matches_reference(*real_engine(workload), workload));
    }

    // Each scenario must really create the situation its name promises
    TEST(BenchWorkloadTest, ScenariosDoWhatTheirNamesSay) {
        // drift: 1000 orders resting, and the cancel of the only order at the best price empties that level every time
        const Workload drift = make_drift(100);
        EXPECT_EQ(drift.live_orders, 1'000U);
        const auto engine = real_engine(drift);
        EXPECT_EQ(send_all(*engine, drift.setup), drift.setup_events);
        const auto *book = engine->find_book(drift.messages.front().symbol);
        EXPECT_EQ(book->best_bid()->price, TOP_BID - 1); // all 100 old prices above are empty
        engine->process_order(drift.messages[0]);
        EXPECT_EQ(book->best_bid()->price, TOP_BID);
        EXPECT_EQ(book->best_bid()->order_count, 1U);
        engine->process_order(drift.messages[1]);
        EXPECT_EQ(book->best_bid()->price, TOP_BID - 1);

        // sweep: 10 adds, then one order that trades with all 10. One event for accepting it, two per trade, one for being filled
        const Workload sweep = make_sweep(10);
        for (std::size_t i = 0; i < 11; ++i) { EXPECT_EQ(sweep.kinds[i], i < 10 ? Kind::ADD : Kind::TRADE); }
        const std::size_t sweeps = sweep.messages.size() / 11;
        EXPECT_EQ(sweep.timed_events, sweeps * (10 * 2 + 22));

        // book: the number of live orders never changes. It finishes fewer orders than the history holds, book-full has already filled it
        const auto cancels = [](const std::vector<InboundOrder> &orders) {
            return static_cast<std::size_t>(std::count_if(orders.begin(), orders.end(), [](const InboundOrder &o) { return o.action == RequestAction::CANCEL; }));
        };
        const Workload fresh = make_book(1'000, false);
        EXPECT_EQ(fresh.live_orders, 1'000U);
        EXPECT_EQ(fresh.live_orders_end, 1'000U);
        EXPECT_LT(cancels(fresh.setup) + cancels(fresh.messages), HISTORY);
        EXPECT_GE(cancels(make_book(1'000, true).setup), HISTORY);

        // bounce: the same kinds of messages whether the price moves or not. Only the number of prices differs, and nothing trades
        const auto prices = [](const Workload &workload) {
            std::set<core::Price> seen;
            for (const InboundOrder &order : workload.messages) { if (order.action == RequestAction::ADD) { seen.insert(order.price); } }
            return seen.size();
        };
        const Workload moving = make_bounce(true);
        const Workload still = make_bounce(false);
        EXPECT_EQ(prices(moving), 5U);
        EXPECT_EQ(prices(still), 1U);
        EXPECT_EQ(moving.kinds, still.kinds);
        EXPECT_EQ(moving.live_orders, 1'001U);
        EXPECT_EQ(std::count(moving.kinds.begin(), moving.kinds.end(), Kind::TRADE), 0);

        // mixed: about 10% of messages trade and the book keeps its size
        const Workload mixed = make_mixed(1'000, 20'000);
        const auto trades = std::count(mixed.kinds.begin(), mixed.kinds.end(), Kind::TRADE);
        EXPECT_GT(trades, 1'000);
        EXPECT_LT(trades, 4'000);
        EXPECT_NEAR(static_cast<double>(mixed.live_orders_end), 1'000, 50);
    }

    // The stop scenarios: nothing fires while parking, and one message sets off the whole cascade
    TEST(BenchWorkloadTest, StopScenariosFireExactlyWhenTheyShould) {
        const Workload stops = make_stops(200);
        EXPECT_EQ(stops.live_orders, 1'200U);
        EXPECT_EQ(stops.live_orders_end, 1'200U);
        for (std::size_t i = 0; i < stops.kinds.size(); ++i) { ASSERT_EQ(stops.kinds[i], i % 2 == 0 ? Kind::CANCEL : Kind::STOP); }

        // 10 stops need 23 untimed messages, then one order causes 11 trades: its own and one per stop
        const Workload cascade = make_cascade(10);
        ASSERT_EQ(cascade.blocks.size(), 24U);
        support::ReferenceBook book(cascade.messages.front().symbol);
        for (const InboundOrder &order : cascade.setup) { book.process(order); }
        for (std::size_t i = 0; i < 3 * cascade.blocks.size(); ++i){
            const auto &events = book.process(cascade.messages[i]);
            const auto trades = std::count_if(events.begin(), events.end(), [](const matching::Event &e) { return e.type == matching::EventType::TRADE; });
            const std::size_t position = i % cascade.blocks.size();
            EXPECT_EQ(trades, position == 23 ? 11 : position == 1 ? 1 : 0) << "message " << i; // position 1 resets the last trade price
        }
        EXPECT_EQ(book.parked_count(), 0U);
    }

    // market: about 95% of the resting orders that finish are cancelled, stops are waiting and some fire, and the engine agrees with the reference
    TEST(BenchWorkloadTest, MarketCancelsAboutNinetyFivePercent) {
        const Workload market = make_market(10'000, 500, 100'000);
        support::ReferenceBook book(market.messages.front().symbol);
        std::set<core::OrderId> rested;
        std::size_t cancelled = 0;
        std::size_t filled = 0;
        std::size_t fired = 0; // messages that set off at least one stop
        const auto replay = [&](const std::vector<InboundOrder> &orders, bool count) {
            for (const InboundOrder &order : orders){
                const std::size_t parked = book.parked_count();
                for (const matching::Event &event : book.process(order)){
                    if (event.type == matching::EventType::ORDER_RESTED) { rested.insert(event.payload.order_rested.order_id); }
                    if (count && event.type == matching::EventType::ORDER_FILLED && rested.contains(event.payload.order_filled.order_id)) { ++filled; }
                }
                if (!count) { continue; }
                if (order.action == RequestAction::CANCEL && rested.contains(order.order_id)) { ++cancelled; }
                if (order.action == RequestAction::ADD && book.parked_count() < parked) { ++fired; }
            }
        };
        replay(market.setup, false);
        replay(market.messages, true);
        const double share = static_cast<double>(cancelled) / static_cast<double>(cancelled + filled);
        EXPECT_GT(share, 0.94);
        EXPECT_LT(share, 0.97);
        EXPECT_GT(fired, 10U);
        EXPECT_NEAR(static_cast<double>(book.parked_count()), 500, 50);
        EXPECT_TRUE(matches_reference(*real_engine(market), market));
    }

    // The chain must visit every line before it repeats. A shorter loop would fit in a faster cache and report a penalty that is too small
    TEST(BenchCacheTest, ChainVisitsEveryLineOnce) {
        constexpr std::size_t LINES = 1'000;
        MemoryChain chain(LINES * sizeof(ChainLine));
        std::set<std::uint64_t> seen;
        for (std::size_t i = 0; i < LINES; ++i){
            chain.walk(1);
            seen.insert(chain.position());
        }
        EXPECT_EQ(seen.size(), LINES);
        EXPECT_EQ(chain.position(), 0U); // back at the start
    }

    // Commas every three digits, whatever the length
    TEST(BenchSummaryTest, WritesLargeNumbersWithCommas) {
        EXPECT_EQ(with_commas(5, 0), "5");
        EXPECT_EQ(with_commas(999.96, 1), "1,000.0");
        EXPECT_EQ(with_commas(23'188.34, 1), "23,188.3");
        EXPECT_EQ(with_commas(1'234'567, 0), "1,234,567");
        EXPECT_EQ(with_commas(-1'234, 0), "-1,234");
        EXPECT_EQ(with_commas(-123, 0), "-123");
    }

    // Everything is compared with the first row that isn't 0. Rows that weren't measured disappear, and without a first row there is nothing to compare with
    TEST(BenchSummaryTest, TableComparesWithTheFirstRow) {
        const std::vector<Row> rows{{0, "a"}, {100, "b"}, {1'000, "c"}};
        EXPECT_EQ(table("TITLE", "levels", "per level", {{1, "b"}, {10, "c"}}, {{"b", {.ns = 40}}, {"c", {.ns = 1'700}}}),
            "TITLE\n"
            "          levels            time       per level     size     time\n"
            "               1         40.0 ns         40.0 ns     1.0x     1.0x\n"
            "              10      1,700.0 ns        170.0 ns    10.0x    42.5x\n\n");
        EXPECT_EQ(table("TITLE", "old prices", "", rows, {{"a", {.ns = 40}}, {"c", {.ns = 1'700}}}),
            "TITLE\n"
            "      old prices            time                     size     time\n"
            "               0         40.0 ns                        -        -\n"
            "           1,000      1,700.0 ns                        -        -\n\n");
        EXPECT_EQ(table("TITLE", "old prices", "", rows, {}), "");
    }

    // Every scenario must show up in the short report, otherwise a new one could be measured without anybody seeing it
    TEST(BenchSummaryTest, ShowsEveryScenario) {
        for (const Scenario &scenario : all_scenarios()){
            if (scenario.name == "drift-25000") { continue; } // left out on purpose, see summary()
            const std::string text = summary({{scenario.name, {.ns = 123, .millions_per_second = 5}}}, {.l1 = 1, .l2 = 7, .memory = 120});
            EXPECT_NE(text.find("123"), std::string::npos) << scenario.name;
        }
    }

    // The name in the list, the name on the workload and therefore the name in runs.jsonl must be the same
    TEST(BenchSummaryTest, ScenarioNamesMatchTheirWorkloads) {
        for (const Scenario &scenario : all_scenarios()){
            if (scenario.name.find("00000") != std::string::npos) { continue; } // the two biggest books take long to build and share their code with the small ones
            EXPECT_EQ(scenario.make().name, scenario.name);
        }
    }

} // namespace
