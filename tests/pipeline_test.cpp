// The dispatcher, the worker and the aggregator, each tested on its own. The tests play the part of the other stages

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "core/spsc_queue.h"
#include "matching/event_text.h"
#include "matching/matching_engine.h"
#include "pipeline/aggregator.h"
#include "pipeline/dispatcher.h"
#include "pipeline/message.h"
#include "pipeline/symbol_router.h"
#include "pipeline/worker.h"
#include "support/reference_book.h"
#include "support/rng.h"

using namespace Nexus;
using pipeline::InboundMessage;
using pipeline::OutboundKind;
using pipeline::OutboundMessage;

namespace {

    const core::Symbol AAPL = core::make_symbol("AAPL");
    const core::Symbol MSFT = core::make_symbol("MSFT");
    const core::Symbol NVDA = core::make_symbol("NVDA");
    const core::Symbol TSLA = core::make_symbol("TSLA");

    using InboundQueue = core::SPSCQueue<InboundMessage, 64>;
    using OutboundQueue = core::SPSCQueue<OutboundMessage, 64>;

    // an order with only the fields that matter here
    matching::InboundOrder order(const core::Symbol &symbol, core::OrderId id) {
        return {.symbol = symbol, .order_id = id};
    }

    // empties a queue into readable text: "message number: order ID @ due time", or "stop"
    std::vector<std::string> drain(InboundQueue &queue) {
        std::vector<std::string> out;
        InboundMessage message;
        while (queue.pop(message)) {
            out.push_back(message.stop ? "stop" : std::to_string(message.message_number) + ": #" + std::to_string(message.order.order_id) + " @ " + std::to_string(message.due_time));
        }
        return out;
    }

    // what a worker would send to the aggregator
    OutboundMessage outbound(pipeline::MessageNumber number, OutboundKind kind, core::TimeStamp due_time = 0) {
        return {.message_number = number, .due_time = due_time, .kind = kind};
    }

    // Writes down everything the aggregator does: "global sequence: message number", "done message number latency"
    // The clock always says 1'000, so every latency is known beforehand
    struct Recorder {
        static constexpr core::TimeStamp NOW = 1'000;
        std::vector<std::string> lines;

        void event(const OutboundMessage &message, core::SequenceNumber global_sequence) {
            lines.push_back(std::to_string(global_sequence) + ": order " + std::to_string(message.message_number));
        }
        void order_done(const OutboundMessage &message) {
            lines.push_back("done " + std::to_string(message.message_number) + " latency " + std::to_string(NOW - message.due_time));
        }
    };

    // ------------------ ROUTER ------------------------------

    // 4 symbols and 2 workers: each worker gets 2. Listing a symbol twice changes nothing, and an unknown symbol goes to worker 0
    TEST(SymbolRouterTest, DealsSymbolsOutEvenly) {
        const std::vector<core::Symbol> symbols{AAPL, MSFT, MSFT, NVDA, TSLA};
        const pipeline::SymbolRouter router(symbols, 2);
        EXPECT_EQ(router.worker_of(AAPL), 0U);
        EXPECT_EQ(router.worker_of(MSFT), 1U);
        EXPECT_EQ(router.worker_of(NVDA), 0U);
        EXPECT_EQ(router.worker_of(TSLA), 1U);
        EXPECT_EQ(router.worker_of(core::make_symbol("NOPE")), 0U);
    }

    // ------------------ DISPATCHER ------------------------------

    // Every order reaches the worker that owns its symbol, in order, with its due time unchanged
    // Message numbers count across all symbols, and the stop message comes after the last order in every queue
    TEST(DispatcherTest, NumbersOrdersAndSendsThemToTheRightWorker) {
        const std::vector<core::Symbol> symbols{AAPL, MSFT};
        auto first = std::make_unique<InboundQueue>();
        auto second = std::make_unique<InboundQueue>();
        pipeline::Dispatcher<InboundQueue> dispatcher(pipeline::SymbolRouter(symbols, 2), {first.get(), second.get()});

        dispatcher.dispatch(order(AAPL, 7), 100);
        dispatcher.dispatch(order(MSFT, 7), 200);
        dispatcher.dispatch(order(AAPL, 8), 300);
        dispatcher.stop();

        EXPECT_EQ(drain(*first), (std::vector<std::string>{"1: #7 @ 100", "3: #8 @ 300", "stop"}));
        EXPECT_EQ(drain(*second), (std::vector<std::string>{"2: #7 @ 200", "stop"}));
        EXPECT_EQ(dispatcher.full_queue_waits(), 0U);
    }

    // A queue with only 2 slots is full almost all the time. The dispatcher must wait and never lose, repeat or reorder an order
    TEST(DispatcherTest, WaitsWhenTheQueueIsFull) {
        constexpr std::uint64_t ORDERS = 50'000;
        using TinyQueue = core::SPSCQueue<InboundMessage, 2>;
        auto queue = std::make_unique<TinyQueue>();
        pipeline::Dispatcher<TinyQueue> dispatcher(pipeline::SymbolRouter({&AAPL, 1}, 1), {queue.get()});

        std::thread thread([&] {
            for (core::OrderId id = 1; id <= ORDERS; ++id) { dispatcher.dispatch(order(AAPL, id), 0); }
            dispatcher.stop();
        });

        // start reading only when the queue is full and the dispatcher has had time to notice. Otherwise a fast reader sometimes keeps it from ever filling up
        while (!queue->full()) {}
        std::this_thread::sleep_for(std::chrono::milliseconds(5));

        std::uint64_t received = 0;
        std::uint64_t mistakes = 0;
        InboundMessage message;
        while (true) {
            if (!queue->pop(message)) { continue; }
            if (message.stop) { break; }
            ++received;
            mistakes += message.message_number != received || message.order.order_id != received ? 1U : 0U;
        }
        thread.join();
        EXPECT_EQ(received, ORDERS);
        EXPECT_EQ(mistakes, 0U);
        EXPECT_GT(dispatcher.full_queue_waits(), 0U);
    }

    // ------------------ WORKER ------------------------------

    using Engine = matching::MatchingEngine<8'192, 512, 65'536, 8'192, 8'192>;

    // One outbound message as text: "message number @ due time symbol kind: event"
    std::string to_text(const OutboundMessage &message) {
        if (message.kind == OutboundKind::WORKER_FINISHED) { return "finished"; }
        const std::string start = std::to_string(message.message_number) + " @ " + std::to_string(message.due_time) + " " + std::string(core::symbol_view(message.symbol));
        switch (message.kind) {
            case OutboundKind::EVENT: return start + " more: " + matching::to_string(message.event);
            case OutboundKind::LAST_EVENT: return start + " last: " + matching::to_string(message.event);
            default: return start + " no events";
        }
    }

    // Four orders, one of each case: some events, no events (a modify that changes nothing), a trade, and an unknown symbol
    // Only the final event of an order is marked as last, and every message carries the number, due time and symbol of its order
    TEST(WorkerTest, MarksTheLastEventOfEveryOrder) {
        auto engine = std::make_unique<Engine>();
        engine->prepare_symbol({&AAPL, 1});
        auto in = std::make_unique<InboundQueue>();
        auto out = std::make_unique<OutboundQueue>();

        in->push({.order = {.symbol = AAPL, .order_id = 1, .side = core::Side::SELL, .price = 100, .quantity = 5}, .message_number = 1, .due_time = 10});
        in->push({.order = {.action = matching::RequestAction::MODIFY, .symbol = AAPL, .order_id = 1, .price = 100, .quantity = 5}, .message_number = 4, .due_time = 20});
        in->push({.order = {.symbol = AAPL, .order_id = 2, .side = core::Side::BUY, .price = 100, .quantity = 5}, .message_number = 6, .due_time = 30});
        in->push({.order = {.symbol = MSFT, .order_id = 3, .price = 100, .quantity = 5}, .message_number = 7, .due_time = 40});
        in->push({.stop = true});

        pipeline::Worker<Engine, InboundQueue, OutboundQueue> worker(*engine, *in, *out);
        worker.run(); // returns by itself, because of the stop message

        std::vector<std::string> lines;
        OutboundMessage message;
        while (out->pop(message)) { lines.push_back(to_text(message)); }
        EXPECT_EQ(lines, (std::vector<std::string>{
            "1 @ 10 AAPL more: accepted #1 quantity 5 @ 100 type 0",
            "1 @ 10 AAPL last: rested #1 5 @ 100",
            "4 @ 20 AAPL no events",
            "6 @ 30 AAPL more: accepted #2 quantity 5 @ 100 type 0",
            "6 @ 30 AAPL more: trade buy #2 sell #1 5 @ 100 match 1",
            "6 @ 30 AAPL more: filled #1 5 @ 100",
            "6 @ 30 AAPL last: filled #2 5 @ 100",
            "7 @ 40 MSFT last: rejected #3 reason 12",
            "finished",
        }));
        EXPECT_EQ(worker.full_queue_waits(), 0U);
    }

    // 20'000 random orders of every type, with only 2 slots in both queues, so the worker is constantly waiting for the test or the other way round
    // What comes out must be exactly what the simple reference book says: same events, same order, nothing lost or repeated
    TEST(WorkerTest, MatchesTheReferenceBookWithTinyQueues) {
        using TinyInbound = core::SPSCQueue<InboundMessage, 2>;
        using TinyOutbound = core::SPSCQueue<OutboundMessage, 2>;
        constexpr std::uint64_t ORDERS = 20'000;

        support::Rng rng(1);
        std::vector<matching::InboundOrder> orders(ORDERS);
        for (std::uint64_t i = 0; i < ORDERS; ++i) {
            auto &o = orders[i];
            o = {.symbol = AAPL,
                .order_id = i + 1,
                .side = rng.percent(50) ? core::Side::BUY : core::Side::SELL,
                .price = static_cast<core::Price>(rng.between(90, 110)),
                .quantity = static_cast<core::Quantity>(rng.between(1, 40)),
                .order_type = static_cast<core::OrderType>(rng.below(9)),
                .trigger_price = static_cast<core::Price>(rng.between(90, 110)),
                .display_quantity = 1};
            if (rng.percent(40)) { // cancel or modify one of the last 60 orders
                o.action = rng.percent(50) ? matching::RequestAction::CANCEL : matching::RequestAction::MODIFY;
                o.order_id = i + 1 - rng.below(std::min<std::uint64_t>(i + 1, 60));
            }
        }

        auto engine = std::make_unique<Engine>();
        engine->prepare_symbol({&AAPL, 1});
        auto in = std::make_unique<TinyInbound>();
        auto out = std::make_unique<TinyOutbound>();
        pipeline::Worker<Engine, TinyInbound, TinyOutbound> worker(*engine, *in, *out);

        std::thread worker_thread([&] { worker.run(); });
        std::thread sender([&] {
            for (std::uint64_t i = 0; i < ORDERS; ++i) {
                while (!in->push({.order = orders[i], .message_number = i + 1, .due_time = i * 10})) {}
            }
            while (!in->push({.stop = true})) {}
        });

        // the test is the aggregator: collect everything first, compare afterwards
        std::vector<OutboundMessage> received;
        do {
            OutboundMessage message;
            while (!out->pop(message)) {}
            received.push_back(message);
        } while (received.back().kind != OutboundKind::WORKER_FINISHED);
        sender.join();
        worker_thread.join();

        support::ReferenceBook reference(AAPL);
        std::size_t at = 0; // the next received message to look at
        for (std::uint64_t i = 0; i < ORDERS; ++i) {
            const auto &expected = reference.process(orders[i]);
            const std::size_t messages = std::max<std::size_t>(expected.size(), 1); // an order without events still sends one message
            ASSERT_LT(at + messages, received.size()) << "order " << i + 1; // the finished message is still to come
            for (std::size_t e = 0; e < messages; ++e, ++at) {
                const OutboundMessage &got = received[at];
                ASSERT_EQ(got.message_number, i + 1);
                ASSERT_EQ(got.due_time, i * 10);
                if (expected.empty()) {
                    ASSERT_EQ(got.kind, OutboundKind::NO_EVENTS) << "order " << i + 1;
                    continue;
                }
                ASSERT_EQ(got.kind, e + 1 == messages ? OutboundKind::LAST_EVENT : OutboundKind::EVENT) << "order " << i + 1;
                ASSERT_EQ(matching::digest(0, got.event), matching::digest(0, expected[e]))
                    << "order " << i + 1 << "\n  worker:    " << matching::to_string(got.event) << "\n  reference: " << matching::to_string(expected[e]);
            }
        }
        EXPECT_EQ(at + 1, received.size()); // only the finished message is left
        EXPECT_GT(worker.full_queue_waits(), 0U);
    }

    // ------------------ AGGREGATOR ------------------------------

    // Two workers. Global sequence numbers have no gaps, the events of one order stay together, and every order is reported as done once
    // Order 3 caused no events: it uses up no global number, but still counts as done and has a latency
    TEST(AggregatorTest, NumbersEventsAndKeepsOrdersTogether) {
        auto first = std::make_unique<OutboundQueue>();
        auto second = std::make_unique<OutboundQueue>();
        first->push(outbound(1, OutboundKind::EVENT, 400));
        first->push(outbound(1, OutboundKind::LAST_EVENT, 400));
        first->push(outbound(3, OutboundKind::NO_EVENTS, 600));
        first->push(outbound(0, OutboundKind::WORKER_FINISHED));
        second->push(outbound(2, OutboundKind::LAST_EVENT, 500));
        second->push(outbound(4, OutboundKind::LAST_EVENT, 700));
        second->push(outbound(0, OutboundKind::WORKER_FINISHED));

        Recorder recorder;
        pipeline::Aggregator<OutboundQueue, Recorder> aggregator({first.get(), second.get()}, recorder);
        aggregator.run(); // returns by itself, because both workers have finished

        EXPECT_EQ(recorder.lines, (std::vector<std::string>{
            "1: order 1", "2: order 1", "done 1 latency 600",
            "3: order 2", "done 2 latency 500",
            "done 3 latency 400",
            "4: order 4", "done 4 latency 300",
        }));
        EXPECT_EQ(aggregator.last_global_sequence(), 4U);
    }

    // The second half of order 1 arrives late, while order 2 is already waiting at the other worker
    // The aggregator must wait for order 1 to finish instead of putting order 2 in the middle of it
    TEST(AggregatorTest, WaitsForTheRestOfAnOrder) {
        auto first = std::make_unique<OutboundQueue>();
        auto second = std::make_unique<OutboundQueue>();
        first->push(outbound(1, OutboundKind::EVENT));
        second->push(outbound(2, OutboundKind::LAST_EVENT));
        second->push(outbound(0, OutboundKind::WORKER_FINISHED));

        Recorder recorder;
        pipeline::Aggregator<OutboundQueue, Recorder> aggregator({first.get(), second.get()}, recorder);
        std::thread thread([&] { aggregator.run(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        first->push(outbound(1, OutboundKind::LAST_EVENT));
        first->push(outbound(0, OutboundKind::WORKER_FINISHED));
        thread.join();

        EXPECT_EQ(recorder.lines, (std::vector<std::string>{
            "1: order 1", "2: order 1", "done 1 latency 1000",
            "3: order 2", "done 2 latency 1000",
        }));
    }

} // namespace
