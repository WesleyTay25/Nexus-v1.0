#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <memory>
#include <vector>

#include "matching/event_text.h"
#include "support/reference_book.h"
#include "support/rng.h"

using namespace Nexus;
using core::OrderType;
using matching::RequestAction;

namespace {

    // Big enough that nothing fills up and no finished ID is forgotten, because the reference book has no limits
    using Engine = matching::MatchingEngine<8'192, 512, 65'536, 8'192, 8'192>;

    // Makes one random request: about 65% new orders of every type, 17% cancels, 18% modifies
    // Some are wrong on purpose (reused IDs, unknown IDs, zero quantity) to exercise the rejections
    matching::InboundOrder random_message(support::Rng &rng, core::Symbol symbol, core::OrderId &next_id) {
        static constexpr std::array TYPES{
            OrderType::LIMIT,
            OrderType::LIMIT,
            OrderType::LIMIT,
            OrderType::MARKET,
            OrderType::IOC,
            OrderType::FOK,
            OrderType::GTC,
            OrderType::STOP,
            OrderType::STOP_LIMIT,
            OrderType::ICEBERG,
            OrderType::POST_ONLY,
        };
        matching::InboundOrder in{.symbol = symbol};
        // A narrow price band makes orders collide all the time.
        in.price = static_cast<core::Price>(rng.between(90, 110));
        in.quantity = static_cast<core::Quantity>(rng.between(1, 40));
        const auto roll = rng.below(100);
        if (roll < 65 || next_id == 1) {
            // 1% reuse an old ID on purpose.
            in.order_id = rng.percent(1) ? rng.between(1, next_id) : next_id;
            next_id = std::max(next_id, in.order_id + 1);
            in.side = rng.percent(50) ? core::Side::BUY : core::Side::SELL;
            in.order_type = TYPES[rng.below(TYPES.size())];
            in.trigger_price = static_cast<core::Price>(rng.between(90, 110));
            in.display_quantity = static_cast<core::Quantity>(rng.between(0, 15));
        } else {
            in.action = roll < 82 ? RequestAction::CANCEL : RequestAction::MODIFY;
            const auto recent = std::min<std::uint64_t>(next_id, 60);
            in.order_id = next_id - rng.below(recent); // sometimes not used yet
            if (rng.percent(1)) {
                in.quantity = 0;
            }
        }
        return in;
    }

    // Both books must show the same prices and visible quantity on both sides
    void expect_same_depth(const Engine::Book &book, const support::ReferenceBook &reference) {
        std::array<matching::PriceLevelView, 512> view{};
        const auto check = [&](core::Side side, auto level, auto end) {
            const std::size_t count = book.copy_levels(side, view);
            for (std::size_t i = 0; i < count; ++i, ++level) {
                ASSERT_NE(level, end);
                std::uint64_t visible = 0;
                for (const auto &order : level->second) {
                    visible += order.display;
                }
                ASSERT_EQ(view[i].price, level->first);
                ASSERT_EQ(view[i].quantity, visible);
            }
            ASSERT_EQ(level, end);
        };
        check(core::Side::BUY, reference.bids().rbegin(), reference.bids().rend());
        check(core::Side::SELL, reference.asks().begin(), reference.asks().end());
    }

    // Sends the same random requests to our engine and to the simple reference book, 200 runs of 2'000 requests
    // After every request the events must be identical and the best bid must stay below the best ask. Depth is compared every 50 requests
    // A failure prints the seed and step, so it can be replayed exactly. Set FUZZ_RUNS for a longer run
    TEST(FuzzTest, EngineMatchesReferenceBook) {
        const char *setting = std::getenv("FUZZ_RUNS");
        const int runs = setting != nullptr ? std::atoi(setting) : 200;
        const core::Symbol symbol = core::make_symbol("FUZZ");

        for (int run = 0; run < runs; ++run) {
            support::Rng rng(static_cast<std::uint64_t>(run));
            auto engine = std::make_unique<Engine>();
            engine->prepare_symbol({&symbol, 1});
            support::ReferenceBook reference(symbol);
            core::OrderId next_id = 1;

            for (int step = 0; step < 2'000; ++step) {
                const auto in = random_message(rng, symbol, next_id);
                const auto actual = engine->process_order(in);
                const auto &expected = reference.process(in);

                const auto where = [&] {
                    return "seed " + std::to_string(run) + ", step " + std::to_string(step);
                };
                ASSERT_EQ(actual.size(), expected.size()) << where();
                for (std::size_t i = 0; i < expected.size(); ++i) {
                    ASSERT_EQ(matching::digest(0, actual[i]), matching::digest(0, expected[i]))
                        << where() << "\n  engine:    " << to_string(actual[i])
                        << "\n  reference: " << to_string(expected[i]);
                }

                const auto *book = engine->find_book(symbol);
                if (book->best_bid() != nullptr && book->best_ask() != nullptr) {
                    ASSERT_LT(book->best_bid()->price, book->best_ask()->price)
                        << "crossed book at " << where();
                }
                if (step % 50 == 0) {
                    expect_same_depth(*book, reference);
                }
            }
        }
    }

} // namespace
