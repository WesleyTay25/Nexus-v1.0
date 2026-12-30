// All stages together on real threads. Compared with the simple reference book, which knows nothing about threads

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "matching/event_text.h"
#include "matching/matching_engine.h"
#include "pipeline/pipeline.h"
#include "support/reference_book.h"
#include "support/rng.h"

using namespace Nexus;
using pipeline::OutboundKind;
using pipeline::OutboundMessage;

namespace {

    // small books, because a book with the normal sizes takes about 310 MB
    using Engine = matching::MatchingEngine<8'192, 512, 65'536, 8'192, 8'192>;

    const std::vector<core::Symbol> SYMBOLS{core::make_symbol("AAPL"), core::make_symbol("MSFT"), core::make_symbol("NVDA"),
        core::make_symbol("TSLA"), core::make_symbol("AMZN"), core::make_symbol("META")};

    // Keeps everything the aggregator hands over. Only read it after the pipeline has stopped
    struct Recorder {
        struct Entry {
            OutboundMessage message;
            core::SequenceNumber global_sequence; // 0 means order_done
        };
        std::vector<Entry> entries;

        void event(const OutboundMessage &message, core::SequenceNumber global_sequence) { entries.push_back({message, global_sequence}); }
        void order_done(const OutboundMessage &message) { entries.push_back({message, 0}); }
    };

    // Random orders of every type, spread over all symbols. About 40% cancel or modify a recent order
    std::vector<matching::InboundOrder> random_orders(std::size_t count) {
        support::Rng rng(1);
        std::vector<matching::InboundOrder> orders(count);
        for (std::size_t i = 0; i < count; ++i) {
            orders[i] = {.symbol = SYMBOLS[rng.below(SYMBOLS.size())],
                .order_id = i + 1,
                .side = rng.percent(50) ? core::Side::BUY : core::Side::SELL,
                .price = static_cast<core::Price>(rng.between(90, 110)),
                .quantity = static_cast<core::Quantity>(rng.between(1, 40)),
                .order_type = static_cast<core::OrderType>(rng.below(9)),
                .trigger_price = static_cast<core::Price>(rng.between(90, 110)),
                .display_quantity = 1};
            if (i > 0 && rng.percent(40)) {
                const auto &target = orders[i - rng.between(1, std::min<std::size_t>(i, 60))];
                orders[i].action = rng.percent(50) ? matching::RequestAction::CANCEL : matching::RequestAction::MODIFY;
                orders[i].order_id = target.order_id;
                orders[i].symbol = target.symbol;
            }
        }
        return orders;
    }

    // With one worker nothing can overtake, so the output must be exactly the reference books' events in the order we sent the orders:
    // global sequence numbers 1, 2, 3..., the right due time, and every order reported as done once, right after its last event
    template <std::size_t QueueSize>
    void expect_one_worker_matches_reference(std::size_t order_count) {
        const auto orders = random_orders(order_count);
        Recorder recorder;
        pipeline::Pipeline<Engine, Recorder, QueueSize, QueueSize> pipeline(SYMBOLS, 1, recorder);
        for (std::size_t i = 0; i < orders.size(); ++i) { pipeline.dispatch(orders[i], i * 10); }
        pipeline.stop();

        std::map<core::Symbol, support::ReferenceBook, core::SymbolLess> references;
        for (const auto &symbol : SYMBOLS) { references.emplace(symbol, support::ReferenceBook(symbol)); }

        core::SequenceNumber global_sequence = 0;
        std::size_t at = 0; // the next entry to look at
        for (std::size_t i = 0; i < orders.size(); ++i) {
            const auto &expected = references.at(orders[i].symbol).process(orders[i]);
            ASSERT_LE(at + expected.size() + 1, recorder.entries.size()) << "order " << i + 1;
            for (const auto &event : expected) {
                const auto &got = recorder.entries[at++];
                ASSERT_EQ(got.global_sequence, ++global_sequence) << "order " << i + 1;
                ASSERT_EQ(got.message.message_number, i + 1);
                ASSERT_EQ(got.message.symbol, orders[i].symbol);
                ASSERT_EQ(matching::digest(0, got.message.event), matching::digest(0, event))
                    << "order " << i + 1 << "\n  pipeline:  " << matching::to_string(got.message.event) << "\n  reference: " << matching::to_string(event);
            }
            const auto &done = recorder.entries[at++];
            ASSERT_EQ(done.global_sequence, 0U) << "order " << i + 1; // 0: this is an order_done
            ASSERT_EQ(done.message.message_number, i + 1);
            ASSERT_EQ(done.message.due_time, i * 10);
        }
        EXPECT_EQ(at, recorder.entries.size()); // nothing extra
        EXPECT_EQ(pipeline.last_global_sequence(), global_sequence);
        if (QueueSize == 2) { EXPECT_GT(pipeline.dispatcher_waits() + pipeline.worker_waits(0), 0U); }
    }

    // normal queues: the stages run at their own speed
    TEST(PipelineTest, OneWorkerMatchesTheReferenceBooks) { expect_one_worker_matches_reference<1'024>(50'000); }

    // 2 slots per queue: every stage keeps having to wait for the next one. Waiting must not lose anything or get stuck
    TEST(PipelineTest, OneWorkerMatchesTheReferenceBooksWithTinyQueues) { expect_one_worker_matches_reference<2>(20'000); }

    // With several workers, orders on different workers may overtake each other, so the output can't be compared as one list. Instead check every promise we make:
    //   each order's events are exactly the reference book's, together and in the right order
    //   global sequence numbers are 1, 2, 3... without gaps
    //   every order is done exactly once, with its own due time
    //   orders on the same worker (so also orders of the same symbol) come out in the order they went in
    template <std::size_t QueueSize>
    void expect_workers_match_references(std::size_t worker_count, std::size_t order_count) {
        SCOPED_TRACE(std::to_string(worker_count) + " workers, queues of " + std::to_string(QueueSize));
        const auto orders = random_orders(order_count);
        Recorder recorder;
        pipeline::Pipeline<Engine, Recorder, QueueSize, QueueSize> pipeline(SYMBOLS, worker_count, recorder);
        for (std::size_t i = 0; i < orders.size(); ++i) { pipeline.dispatch(orders[i], i * 10); }
        pipeline.stop();

        // what every order should cause, worked out without any threads
        std::map<core::Symbol, support::ReferenceBook, core::SymbolLess> references;
        for (const auto &symbol : SYMBOLS) { references.emplace(symbol, support::ReferenceBook(symbol)); }
        std::vector<std::vector<matching::Event>> expected;
        for (const auto &order : orders) { expected.push_back(references.at(order.symbol).process(order)); }

        const pipeline::SymbolRouter router(SYMBOLS, worker_count);
        std::vector<pipeline::MessageNumber> last_number(worker_count, 0); // the last order that came out of each worker
        core::SequenceNumber global_sequence = 0;
        std::size_t orders_done = 0;
        for (std::size_t at = 0; at < recorder.entries.size(); ++at) {
            const std::size_t number = recorder.entries[at].message.message_number;
            ASSERT_GE(number, 1U);
            ASSERT_LE(number, orders.size());
            for (const auto &event : expected[number - 1]) {
                ASSERT_LT(at, recorder.entries.size());
                const auto &got = recorder.entries[at++];
                ASSERT_EQ(got.message.message_number, number) << "another order in the middle of this one";
                ASSERT_EQ(got.global_sequence, ++global_sequence);
                ASSERT_EQ(matching::digest(0, got.message.event), matching::digest(0, event)) << "order " << number;
            }
            ASSERT_LT(at, recorder.entries.size());
            const auto &done = recorder.entries[at];
            ASSERT_EQ(done.global_sequence, 0U) << "order " << number << " has too many events"; // 0: this is an order_done
            ASSERT_EQ(done.message.message_number, number);
            ASSERT_EQ(done.message.due_time, (number - 1) * 10);
            auto &last = last_number[router.worker_of(orders[number - 1].symbol)];
            ASSERT_GT(number, last) << "overtaken on its own worker, or done twice";
            last = number;
            ++orders_done;
        }
        EXPECT_EQ(orders_done, orders.size());
        EXPECT_EQ(pipeline.last_global_sequence(), global_sequence);
    }

    TEST(PipelineTest, TwoWorkersMatchTheReferenceBooks) { expect_workers_match_references<1'024>(2, 50'000); }
    TEST(PipelineTest, FourWorkersMatchTheReferenceBooks) { expect_workers_match_references<1'024>(4, 50'000); }

    // 2 slots per queue, so the dispatcher, all workers and the aggregator keep having to wait for each other
    TEST(PipelineTest, TwoWorkersMatchTheReferenceBooksWithTinyQueues) { expect_workers_match_references<2>(2, 20'000); }
    TEST(PipelineTest, FourWorkersMatchTheReferenceBooksWithTinyQueues) { expect_workers_match_references<2>(4, 20'000); }

    // More workers than symbols: some workers never get an order. They must still stop, and nothing may wait for them
    TEST(PipelineTest, WorkersWithoutSymbolsDoNoHarm) { expect_workers_match_references<64>(8, 5'000); }

    // Starts and stops 200 pipelines, with 1 to 4 workers and 0 to 9 orders each. Shutdown must never hang or lose the orders still in the queues
    // stop() is called twice, once, or not at all (then the destructor does it)
    TEST(PipelineTest, StopsCleanlyWithOrdersStillInTheQueues) {
        using SmallEngine = matching::MatchingEngine<64, 16, 256, 16, 64>;
        for (std::size_t run = 0; run < 200; ++run) {
            const std::size_t orders = run % 10;
            Recorder recorder;
            {
                pipeline::Pipeline<SmallEngine, Recorder> pipeline(SYMBOLS, 1 + run % 4, recorder);
                for (std::size_t i = 0; i < orders; ++i) { pipeline.dispatch({.symbol = SYMBOLS[i % SYMBOLS.size()], .order_id = i + 1, .price = 100, .quantity = 1}, 0); }
                for (std::size_t i = 0; i < run % 3; ++i) { pipeline.stop(); }
            }
            ASSERT_EQ(recorder.entries.size(), orders * 3) << "run " << run; // accepted, rested, done
        }
    }

    // The output takes 1 ms per order, so the worker is done long before the aggregator. stop() must still wait until all 20 orders have come out
    TEST(PipelineTest, StopWaitsForASlowOutput) {
        struct SlowCounter {
            int orders{0};
            void event(const OutboundMessage &, core::SequenceNumber) {}
            void order_done(const OutboundMessage &) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                ++orders;
            }
        };
        SlowCounter output;
        pipeline::Pipeline<Engine, SlowCounter> pipeline(SYMBOLS, 1, output);
        for (core::OrderId id = 1; id <= 20; ++id) { pipeline.dispatch({.symbol = SYMBOLS[0], .order_id = id, .price = 100, .quantity = 1}, 0); }
        pipeline.stop();
        EXPECT_EQ(output.orders, 20);
    }

} // namespace
