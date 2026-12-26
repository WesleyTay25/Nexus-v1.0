// Replaces the global operator new to prove the hot path never calls it.
#include <gtest/gtest.h>

#include <atomic>
#include <cstdlib>
#include <memory>
#include <new>
#include <vector>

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
void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }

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

    } // namespace
} // namespace Nexus
