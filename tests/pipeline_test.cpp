// The dispatcher and the aggregator, each tested on its own. There is no worker yet, so the tests play its part

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "core/spsc_queue.h"
#include "pipeline/aggregator.h"
#include "pipeline/dispatcher.h"
#include "pipeline/message.h"
#include "pipeline/symbol_router.h"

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
