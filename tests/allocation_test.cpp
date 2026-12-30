// Replaces the global operator new to prove the hot path never calls it.
#include <gtest/gtest.h>

#include <atomic>
#include <cstdlib>
#include <memory>
#include <new>
#include <utility>
#include <vector>

#include "core/spsc_queue.h"
#include "pipeline/aggregator.h"
#include "pipeline/dispatcher.h"
#include "pipeline/pipeline.h"
#include "pipeline/worker.h"
#include "support/reference_book.h"
#include "support/rng.h"

namespace {
    // how many times this program has asked for heap memory
    std::atomic<std::uint64_t> g_allocations{0};
}

// Our own versions of new and delete: same behaviour, but new also counts
void *operator new(std::size_t size) {
    g_allocations.fetch_add(1, std::memory_order_relaxed);
    if (void *p = std::malloc(size == 0 ? 1 : size)) {
        return p;
    }
    std::abort();
}
// used for types that need a whole cache line to themselves, such as the queues
void *operator new(std::size_t size, std::align_val_t alignment) {
    g_allocations.fetch_add(1, std::memory_order_relaxed);
    void *p = nullptr;
    if (posix_memalign(&p, static_cast<std::size_t>(alignment), size) == 0) {
        return p;
    }
    std::abort();
}
void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }
void operator delete(void *p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void *p, std::size_t, std::align_val_t) noexcept { std::free(p); }

namespace Nexus {
    namespace {

        // Builds 100'000 random requests first, then counts heap allocations while the engine processes them. There must be none
        // Only 1'024 finished IDs are remembered, so forgetting old ones is covered too
        TEST(AllocationTest, ProcessingOrdersNeverTouchesTheHeap) {
            const core::Symbol symbol = core::make_symbol("HEAP");
            auto engine = std::make_unique<matching::MatchingEngine<8'192, 512, 65'536, 8'192, 1'024>>();
            engine->prepare_symbol({&symbol, 1});

            support::Rng rng(1);
            std::vector<matching::InboundOrder> messages(100'000);
            core::OrderId id = 0;
            for (auto &m : messages) {
                m = {.symbol = symbol,
                    .order_id = ++id,
                    .side = rng.percent(50) ? core::Side::BUY : core::Side::SELL,
                    .price = static_cast<core::Price>(rng.between(90, 110)),
                    .quantity = static_cast<core::Quantity>(rng.between(1, 40)),
                    .order_type = static_cast<core::OrderType>(rng.below(9)),
                    .trigger_price = static_cast<core::Price>(rng.between(90, 110)),
                    .display_quantity = 1};
                if (rng.percent(40)) {
                    m.action = matching::RequestAction::CANCEL;
                    m.order_id = rng.between(1, id);
                }
            }

            const std::uint64_t before = g_allocations.load();
            std::size_t events = 0;
            for (const auto &m : messages) {
                events += engine->process_order(m).size();
            }
            EXPECT_EQ(g_allocations.load() - before, 0U);
            EXPECT_GT(events, messages.size());
        }

        // Counts heap allocations while the dispatcher and the aggregator are created and pass on 100'000 orders. There must be none
        // The queues and the router are made beforehand, at startup. The test plays the worker and answers every order with one event
        TEST(AllocationTest, DispatcherAndAggregatorNeverTouchTheHeap) {
            using InboundQueue = core::SPSCQueue<pipeline::InboundMessage, 1'024>;
            using OutboundQueue = core::SPSCQueue<pipeline::OutboundMessage, 1'024>;
            struct Counter { // the aggregator's output: only counts
                std::uint64_t events{0};
                std::uint64_t orders{0};
                void event(const pipeline::OutboundMessage &, core::SequenceNumber) { ++events; }
                void order_done(const pipeline::OutboundMessage &) { ++orders; }
            };

            const std::vector<core::Symbol> symbols{core::make_symbol("AAPL"), core::make_symbol("MSFT")};
            const std::unique_ptr<InboundQueue> in[2]{std::make_unique<InboundQueue>(), std::make_unique<InboundQueue>()};
            const std::unique_ptr<OutboundQueue> out[2]{std::make_unique<OutboundQueue>(), std::make_unique<OutboundQueue>()};
            pipeline::SymbolRouter router(symbols, 2);
            Counter counter;

            const std::uint64_t before = g_allocations.load();
            pipeline::Dispatcher<InboundQueue> dispatcher(std::move(router), {in[0].get(), in[1].get()});
            for (core::OrderId id = 1; id <= 100'000; id += 1'000) {
                // 1'000 orders at a time, so everything fits in the queues and one thread is enough
                for (core::OrderId i = 0; i < 1'000; ++i) { dispatcher.dispatch({.symbol = symbols[i % 2], .order_id = id + i}, 0); }
                for (std::size_t worker = 0; worker < 2; ++worker) {
                    pipeline::InboundMessage message;
                    while (in[worker]->pop(message)) {
                        out[worker]->push({.message_number = message.message_number, .kind = pipeline::OutboundKind::LAST_EVENT});
                    }
                    out[worker]->push({.kind = pipeline::OutboundKind::WORKER_FINISHED});
                }
                pipeline::Aggregator<OutboundQueue, Counter> aggregator({out[0].get(), out[1].get()}, counter);
                aggregator.run();
            }
            EXPECT_EQ(g_allocations.load() - before, 0U);
            EXPECT_EQ(counter.events, 100'000U);
            EXPECT_EQ(counter.orders, 100'000U);
        }

        // Counts heap allocations while a worker is created and handles 100'000 orders. There must be none
        // The engine and the queues are made beforehand, at startup
        TEST(AllocationTest, WorkerNeverTouchesTheHeap) {
            using Engine = matching::MatchingEngine<8'192, 512, 65'536, 8'192, 1'024>;
            using InboundQueue = core::SPSCQueue<pipeline::InboundMessage, 1'024>;
            using OutboundQueue = core::SPSCQueue<pipeline::OutboundMessage, 8'192>;

            const core::Symbol symbol = core::make_symbol("HEAP");
            auto engine = std::make_unique<Engine>();
            engine->prepare_symbol({&symbol, 1});
            auto in = std::make_unique<InboundQueue>();
            auto out = std::make_unique<OutboundQueue>();

            const std::uint64_t before = g_allocations.load();
            pipeline::Worker<Engine, InboundQueue, OutboundQueue> worker(*engine, *in, *out);
            std::uint64_t trades = 0;
            for (core::OrderId id = 1; id <= 100'000; id += 1'000) {
                // 1'000 orders at a time, so everything fits in the queues and one thread is enough. Every second order trades with the one before it
                for (core::OrderId i = 0; i < 1'000; ++i) {
                    in->push({.order = {.symbol = symbol, .order_id = id + i, .side = i % 2 == 0 ? core::Side::SELL : core::Side::BUY, .price = 100, .quantity = 5}});
                }
                in->push({.stop = true});
                worker.run();
                pipeline::OutboundMessage message;
                while (out->pop(message)) {
                    trades += message.kind != pipeline::OutboundKind::WORKER_FINISHED && message.event.type == matching::EventType::TRADE ? 1U : 0U;
                }
            }
            EXPECT_EQ(g_allocations.load() - before, 0U);
            EXPECT_EQ(trades, 50'000U);
        }

        // The complete pipeline on real threads, with 1 and 4 workers. Creating it allocates, but sending 100'000 orders through and stopping it must not
        TEST(AllocationTest, RunningPipelineNeverTouchesTheHeap) {
            struct Counter { // the pipeline's output: only counts
                std::uint64_t events{0};
                std::uint64_t orders{0};
                void event(const pipeline::OutboundMessage &, core::SequenceNumber) { ++events; }
                void order_done(const pipeline::OutboundMessage &) { ++orders; }
            };
            using Engine = matching::MatchingEngine<8'192, 512, 65'536, 8'192, 1'024>;

            const std::vector<core::Symbol> symbols{core::make_symbol("AAPL"), core::make_symbol("MSFT"), core::make_symbol("NVDA"), core::make_symbol("TSLA")};
            for (const std::size_t workers : {1U, 4U}) {
                Counter counter;
                const std::uint64_t at_start = g_allocations.load();
                pipeline::Pipeline<Engine, Counter> pipeline(symbols, workers, counter);

                const std::uint64_t before = g_allocations.load();
                EXPECT_GT(before, at_start); // shows that the counter works
                // two orders per symbol in turn: a sell and a buy at the same price, which trade with each other
                for (core::OrderId id = 0; id < 100'000; ++id) {
                    pipeline.dispatch({.symbol = symbols[id / 2 % 4], .order_id = id + 1, .side = id % 2 == 0 ? core::Side::SELL : core::Side::BUY, .price = 100, .quantity = 5}, 0);
                }
                pipeline.stop();
                EXPECT_EQ(g_allocations.load() - before, 0U) << workers << " workers";
                EXPECT_EQ(counter.orders, 100'000U);
                EXPECT_EQ(counter.events, 300'000U); // per pair: accepted, rested, accepted, trade, filled, filled
            }
        }

    } // namespace
} // namespace Nexus
