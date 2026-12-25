#include <gtest/gtest.h>

#include <array>
#include <memory>

#include "matching/event_text.h"
#include "matching/matching_engine.h"

using namespace Nexus;
using matching::RequestAction;

namespace {

    // A sell in AAPL must not trade with a buy in NVDA, even with the same order ID
    // Guards fix 1.5: a mistyped symbol (AAPLL) gets a rejection instead of a brand new book
    TEST(MatchingEngineTest, KeepsSymbolsApartAndRejectsUnknownOnes) {
        matching::MatchingEngine<64, 16, 256, 16> engine;
        const std::array symbols{core::make_symbol("AAPL"), core::make_symbol("NVDA")};
        engine.prepare_symbol(symbols);

        engine.process_order(
            {.symbol = symbols[0], .order_id = 1, .side = core::Side::SELL, .price = 100, .quantity = 5});
        const auto other = engine.process_order(
            {.symbol = symbols[1], .order_id = 1, .side = core::Side::BUY, .price = 100, .quantity = 5});
        ASSERT_EQ(other.size(), 2U);
        EXPECT_EQ(to_string(other[1]), "rested #1 5 @ 100");

        // Part 1 built a whole new book here.
        const auto typo = engine.process_order(
            {.action = RequestAction::CANCEL, .symbol = core::make_symbol("AAPLL"), .order_id = 1});
        ASSERT_EQ(typo.size(), 1U);
        EXPECT_EQ(to_string(typo[0]), "rejected #1 reason 12"); // unknown symbol, a reason that fix 1.5 adds
        EXPECT_EQ(engine.find_book(core::make_symbol("AAPLL")), nullptr);
    }

    // digest() leaves the symbol out, so the fuzz test would not notice events labelled with the wrong one
    TEST(MatchingEngineTest, EventsCarryTheSymbolOfTheirBook) {
        matching::MatchingEngine<64, 16, 256, 16> engine;
        const std::array symbols{core::make_symbol("AAPL"), core::make_symbol("NVDA")};
        engine.prepare_symbol(symbols);

        for (const core::Symbol &symbol : symbols) {
            engine.process_order(
                {.symbol = symbol, .order_id = 1, .side = core::Side::SELL, .price = 100, .quantity = 5});
            // trades 5 and rests 3, so accepted, trade and rested all appear
            const auto events = engine.process_order(
                {.symbol = symbol, .order_id = 2, .side = core::Side::BUY, .price = 100, .quantity = 8});

            int checked = 0;
            for (const auto &event : events) {
                if (event.type == matching::EventType::ORDER_ACCEPTED) {
                    EXPECT_EQ(event.payload.order_accepted.symbol, symbol);
                    ++checked;
                } else if (event.type == matching::EventType::TRADE) {
                    EXPECT_EQ(event.payload.trade.symbol, symbol);
                    ++checked;
                } else if (event.type == matching::EventType::ORDER_RESTED) {
                    EXPECT_EQ(event.payload.order_rested.symbol, symbol);
                    ++checked;
                }
            }
            EXPECT_EQ(checked, 3);
        }
    }

} // namespace
