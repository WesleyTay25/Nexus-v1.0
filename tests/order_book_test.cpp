#include <gtest/gtest.h>

#include <array>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "matching/event_text.h"
#include "matching/order_book.h"

using namespace Nexus;
using core::OrderType;
using core::Side;
using Lines = std::vector<std::string>;

namespace {

    constexpr Side BUY = Side::BUY;
    constexpr Side SELL = Side::SELL;

    // Reject reasons in the expected text (ReasonCode in matching/events.h):
    //   1 zero quantity     2 bad price            3 book empty        4 duplicate ID
    //   5 order not found   6 order not active     7 not enough for fill-or-kill
    //   8 post-only would trade   10 bad iceberg size   11 order pool full
    //   12 unknown symbol (added by fix 1.5)   13 stop book full (added by fix 1.6)

    // Small capacities, so "full" is quick to reach: 256 orders, 32 price levels, 1024 events, 16 stops a side, 1024 finished IDs remembered
    using Book = matching::OrderBook<256, 32, 1024, 16, 1024>;

    // Every OrderBookTest below starts with a fresh, empty book and uses these short helpers
    class OrderBookTest : public testing::Test {
        protected:
        // events -> readable text, so a test can compare whole lines
        template <typename Events> static Lines lines(const Events &events) {
            Lines out;
            for (const auto &event : events) {
                out.push_back(to_string(event));
            }
            return out;
        }
        // send a new order, get its events back as text (a plain LIMIT order unless told otherwise)
        Lines add(core::OrderId id, Side side, core::Price price, core::Quantity quantity,
            OrderType type = OrderType::LIMIT, core::Price trigger = 0, core::Quantity display = 0) {
            return lines(book->add_order(id, side, price, quantity, type, 1, 1, trigger, display));
        }
        // send a STOP order: waits for the trigger price, then becomes a market order
        Lines stop(core::OrderId id, Side side, core::Price trigger, core::Quantity quantity) {
            return add(id, side, 0, quantity, OrderType::STOP, trigger);
        }
        // cancel an order by ID
        Lines cancel(core::OrderId id) { return lines(book->cancel_order(id)); }
        // change an order's quantity and price
        Lines modify(core::OrderId id, core::Quantity quantity, core::Price price) {
            return lines(book->modify_order(id, quantity, price));
        }
        // keep only the trade lines, for tests that only care who traded with whom
        static Lines trades(const Lines &all) {
            Lines out;
            for (const auto &line : all) {
                if (line.starts_with("trade")) {
                    out.push_back(line.substr(0, line.find(" match")));
                }
            }
            return out;
        }

        std::unique_ptr<Book> book = std::make_unique<Book>(core::make_symbol("TEST"));
    };

    // Buy into an empty book: accepted, then rests as the best bid
    TEST_F(OrderBookTest, RestsWhenNothingCrosses) {
        EXPECT_EQ(
            add(1, BUY, 100, 10), (Lines{"accepted #1 quantity 10 @ 100 type 0", "rested #1 10 @ 100"}));
        ASSERT_NE(book->best_bid(), nullptr);
        EXPECT_EQ(book->best_bid()->price, 100);
        EXPECT_EQ(book->best_ask(), nullptr);
    }

    // Price-time priority: the buyer takes the cheapest price first (100 before 101), and at 100 the older order (#2 before #3)
    TEST_F(OrderBookTest, FillsBestPriceThenOldestOrder) {
        add(1, SELL, 101, 5);
        add(2, SELL, 100, 5);
        add(3, SELL, 100, 5);
        EXPECT_EQ(trades(add(4, BUY, 101, 12)),
            (Lines{"trade buy #4 sell #2 5 @ 100", "trade buy #4 sell #3 5 @ 100",
                "trade buy #4 sell #1 2 @ 101"}));
    }

    // Buy 8 against a sell of 5: trades 5, rests 3. Also pins down the full event order: accepted, trade, seller filled, buyer part-filled, rested
    TEST_F(OrderBookTest, UnfilledRemainderRests) {
        add(1, SELL, 100, 5);
        EXPECT_EQ(add(2, BUY, 100, 8),
            (Lines{"accepted #2 quantity 8 @ 100 type 0", "trade buy #2 sell #1 5 @ 100 match 1",
                "filled #1 5 @ 100", "part-filled #2 5 @ 100, 3 left", "rested #2 3 @ 100"}));
    }

    // Immediate-or-cancel: buys the 5 available and cancels the other 3 instead of resting
    TEST_F(OrderBookTest, IocCancelsRemainder) {
        add(1, SELL, 100, 5);
        EXPECT_EQ(add(2, BUY, 100, 8, OrderType::IOC).back(), "cancelled #2 3");
        EXPECT_EQ(book->live_orders(), 0U);
    }

    // Market order: rejected on an empty book, otherwise takes every price (100 and 200) and cancels what is left
    TEST_F(OrderBookTest, MarketSweepsAndNeverRests) {
        EXPECT_EQ(add(1, BUY, 0, 5, OrderType::MARKET), (Lines{"rejected #1 reason 3"}));
        add(2, SELL, 100, 5);
        add(3, SELL, 200, 5);
        EXPECT_EQ(add(4, BUY, 0, 20, OrderType::MARKET).back(), "cancelled #4 10");
    }

    // Fill-or-kill: 6 wanted but 5 available is rejected without trading, exactly 5 fills
    TEST_F(OrderBookTest, FokIsAllOrNothing) {
        add(1, SELL, 100, 5);
        EXPECT_EQ(add(2, BUY, 100, 6, OrderType::FOK), (Lines{"rejected #2 reason 7"}));
        EXPECT_EQ(add(3, BUY, 100, 5, OrderType::FOK).back(), "filled #3 5 @ 100");
    }

    // Guards fix 1.4. An iceberg of 30 shows only 10, but a fill-or-kill for 25 can really fill, so it must
    TEST_F(OrderBookTest, FokCountsHiddenIcebergQuantity) {
        add(1, SELL, 100, 30, OrderType::ICEBERG, 0, 10);
        EXPECT_EQ(add(2, BUY, 100, 25, OrderType::FOK).back(), "filled #2 25 @ 100");
    }

    // Post-only: rejected if it would trade straight away, rests if it wouldn't
    TEST_F(OrderBookTest, PostOnlyNeverTakes) {
        add(1, SELL, 100, 5);
        EXPECT_EQ(add(2, BUY, 100, 5, OrderType::POST_ONLY), (Lines{"rejected #2 reason 8"}));
        EXPECT_EQ(add(3, BUY, 99, 5, OrderType::POST_ONLY).back(), "rested #3 5 @ 99");
    }

    // Guards fix 1.3. Moving a post-only order to a price that would trade is rejected, and the original order stays at 99
    TEST_F(OrderBookTest, ModifyCannotMakePostOnlyTake) {
        add(1, SELL, 100, 5);
        add(2, BUY, 99, 5, OrderType::POST_ONLY);
        EXPECT_EQ(modify(2, 5, 100), (Lines{"rejected #2 reason 8"}));
        ASSERT_NE(book->best_bid(), nullptr) << "the original order must survive";
        EXPECT_EQ(book->best_bid()->price, 99);
    }

    // After its visible 10 are sold, the iceberg refills behind order #2, so the trades go #1, #2, #1
    TEST_F(OrderBookTest, IcebergRefillGoesToTheBack) {
        add(1, SELL, 100, 20, OrderType::ICEBERG, 0, 10);
        add(2, SELL, 100, 10);
        EXPECT_EQ(trades(add(3, BUY, 100, 25)),
            (Lines{"trade buy #3 sell #1 10 @ 100", "trade buy #3 sell #2 10 @ 100",
                "trade buy #3 sell #1 5 @ 100"}));
    }

    // Guards fix 1.4. Going from 30 to 15 only touches hidden size (10 still showing), but the owner must still get an event
    // Buying 20 afterwards proves only 15 were left: 10 showing, then 5 hidden
    TEST_F(OrderBookTest, ReducingOnlyHiddenQuantityIsStillAcknowledged) {
        add(1, SELL, 100, 30, OrderType::ICEBERG, 0, 10);
        EXPECT_EQ(modify(1, 15, 100), (Lines{"reduced #1 to 15 showing 10"}));
        EXPECT_EQ(trades(add(2, BUY, 100, 20)),
            (Lines{"trade buy #2 sell #1 10 @ 100", "trade buy #2 sell #1 5 @ 100"}));
    }

    // Reducing #1 keeps its place at the front. Increasing it sends it behind #2
    TEST_F(OrderBookTest, ReduceKeepsPriorityIncreaseLosesIt) {
        add(1, SELL, 100, 10);
        add(2, SELL, 100, 10);
        modify(1, 5, 100);
        EXPECT_EQ(trades(add(3, BUY, 100, 1)), (Lines{"trade buy #3 sell #1 1 @ 100"}));
        modify(1, 10, 100);
        EXPECT_EQ(trades(add(4, BUY, 100, 1)), (Lines{"trade buy #4 sell #2 1 @ 100"}));
    }

    // Raising a normal buy from 99 to 100 meets the sell at 100, so it trades
    TEST_F(OrderBookTest, ModifyThroughTheSpreadTrades) {
        add(1, SELL, 100, 5);
        add(2, BUY, 99, 5);
        EXPECT_EQ(trades(modify(2, 5, 100)), (Lines{"trade buy #2 sell #1 5 @ 100"}));
    }

    // One line per kind of bad input: zero quantity, zero price, showing more than the iceberg's size, reused ID, then modify to zero quantity
    // The last line (modify to price 0) guards fix 1.3
    TEST_F(OrderBookTest, RejectsBadInput) {
        EXPECT_EQ(add(1, BUY, 100, 0), (Lines{"rejected #1 reason 1"}));
        EXPECT_EQ(add(1, BUY, 0, 5), (Lines{"rejected #1 reason 2"}));
        EXPECT_EQ(add(1, BUY, 100, 5, OrderType::ICEBERG, 0, 6), (Lines{"rejected #1 reason 10"}));
        add(1, BUY, 100, 5);
        EXPECT_EQ(add(1, BUY, 100, 5), (Lines{"rejected #1 reason 4"}));
        EXPECT_EQ(modify(1, 0, 100), (Lines{"rejected #1 reason 1"}));
        EXPECT_EQ(modify(1, 5, 0), (Lines{"rejected #1 reason 2"}));
    }

    // Cancelling twice says 'not active' (6), cancelling an ID never seen says 'not found' (5)
    TEST_F(OrderBookTest, CancelTellsFinishedFromUnknown) {
        add(1, BUY, 100, 5);
        EXPECT_EQ(cancel(1), (Lines{"cancelled #1 5"}));
        EXPECT_EQ(cancel(1), (Lines{"rejected #1 reason 6"}));
        EXPECT_EQ(cancel(2), (Lines{"rejected #2 reason 5"}));
    }

    // When the best ask (100) is cancelled, 101 becomes the best ask and the empty level is freed
    TEST_F(OrderBookTest, CancellingTheBestLevelExposesTheNext) {
        add(1, SELL, 100, 5);
        add(2, SELL, 101, 5);
        cancel(1);
        EXPECT_EQ(book->best_ask()->price, 101);
        EXPECT_EQ(book->live_levels(), 1U);
    }

    // Stops at 105 (buy) and 95 (sell). A trade at 104 fires neither, a trade at 105 fires only the buy stop
    TEST_F(OrderBookTest, StopsFireOnTheRightSide) {
        add(1, SELL, 100, 1);
        add(2, BUY, 100, 1); // last trade 100
        stop(3, BUY, 105, 1);
        stop(4, SELL, 95, 1);
        add(5, SELL, 104, 1);
        EXPECT_EQ(trades(add(6, BUY, 104, 1)).size(), 1U) << "104 reaches neither";
        add(7, SELL, 105, 2);
        EXPECT_EQ(trades(add(8, BUY, 105, 1)),
            (Lines{"trade buy #8 sell #7 1 @ 105", "trade buy #3 sell #7 1 @ 105"}));
    }

    // Guards fix 1.1. Buy 20 at 100: takes the 5 for sale, rests 15, and only then does the stop-limit sell (#1) fire into those 15
    // It used to fire too early and rest at 100, leaving a bid and an ask both at 100
    TEST_F(OrderBookTest, StopLimitCannotLeaveTheBookCrossed) {
        add(1, SELL, 100, 10, OrderType::STOP_LIMIT, 100);
        add(2, SELL, 100, 5);
        EXPECT_EQ(trades(add(3, BUY, 100, 20)),
            (Lines{"trade buy #3 sell #2 5 @ 100", "trade buy #3 sell #1 10 @ 100"}));
        EXPECT_EQ(book->best_ask(), nullptr);
        EXPECT_EQ(book->best_bid()->total_quantity, 5U);
    }

    // Guards fix 1.1. The first trade is at 90, already below sell stops at 98 and 95. A falling price reaches 98 first, so #2 must sell before #1
    TEST_F(OrderBookTest, HighestSellStopFiresFirstOnAGap) {
        stop(1, SELL, 95, 5);
        stop(2, SELL, 98, 5);
        add(3, BUY, 90, 1);
        add(4, BUY, 89, 5);
        add(5, BUY, 80, 5);
        EXPECT_EQ(
            trades(add(6, SELL, 90, 1)), (Lines{"trade buy #3 sell #6 1 @ 90", "trade buy #4 sell #2 5 @ 89",
                                             "trade buy #5 sell #1 5 @ 80"}));
    }

    // Guards fix 1.1. The last trade was 100, so a buy stop at 99 is already past its trigger when it arrives and fires at once
    TEST_F(OrderBookTest, StopAlreadyThroughItsTriggerFiresAtOnce) {
        add(1, SELL, 100, 1);
        add(2, BUY, 100, 1);
        add(3, SELL, 105, 5);
        EXPECT_EQ(trades(stop(4, BUY, 99, 5)), (Lines{"trade buy #4 sell #3 5 @ 105"}));
    }

    // The book holds 256 orders. Number 257 is rejected, and cancelling one makes room again
    TEST_F(OrderBookTest, FullOrderPoolRejectsThenRecovers) {
        for (core::OrderId id = 1; id <= 256; ++id) {
            ASSERT_EQ(add(id, BUY, 100, 1).size(), 2U);
        }
        EXPECT_EQ(add(257, BUY, 100, 1), (Lines{"rejected #257 reason 11"}));
        cancel(7);
        EXPECT_EQ(add(258, BUY, 100, 1).back(), "rested #258 1 @ 100");
    }

    // Guards fix 1.8. The book holds 32 price levels. An order at a 33rd price is cancelled, not a crash, and an existing price still works
    // Moving an order to a 33rd price cancels it too. Once a level empties, new prices work again
    TEST_F(OrderBookTest, NoRoomForAnotherLevelCancelsInsteadOfAborting) {
        for (core::OrderId id = 1; id <= 32; ++id) {
            add(id, BUY, static_cast<core::Price>(id), 1);
        }
        EXPECT_EQ(add(33, BUY, 33, 1).back(), "cancelled #33 1");
        EXPECT_EQ(book->best_bid()->price, 32) << "the cancelled order must not become the best bid";
        EXPECT_EQ(add(34, BUY, 5, 1).back(), "rested #34 1 @ 5");
        EXPECT_EQ(modify(34, 1, 40).back(), "cancelled #34 1");
        EXPECT_EQ(book->live_orders(), 32U);
        cancel(1);
        EXPECT_EQ(add(35, BUY, 33, 1).back(), "rested #35 1 @ 33");
    }

    // Guards fix 1.6. Each side holds 16 stops. The 17th buy stop is rejected, the sell side is unaffected, and cancelling a stop makes room again
    TEST_F(OrderBookTest, FullStopBookRejects) {
        for (core::OrderId id = 1; id <= 16; ++id) {
            stop(id, BUY, 100, 1);
        }
        EXPECT_EQ(stop(17, BUY, 100, 1), (Lines{"rejected #17 reason 13"}));
        EXPECT_EQ(stop(18, SELL, 100, 1).size(), 1U) << "the sell side has its own room";
        cancel(3);
        EXPECT_EQ(stop(19, BUY, 100, 1).size(), 1U) << "a cancelled stop gives its place back";
    }

    // Guards experiment 1 (erasing empty price levels): 5'000 different prices used to run out of room, because empty ones stayed in the map
    // 200'000 orders are added and cancelled one at a time, so the book is always nearly empty and must never run out
    // Part 1 crashed here because IDs, prices and stops were never given back
    TEST_F(OrderBookTest, RunsForeverWithBoundedMemory) {
        for (core::OrderId id = 1; id <= 200'000; ++id) {
            const auto price = static_cast<core::Price>(id % 5'000 + 1);
            if (id % 3 == 0) {
                stop(id, BUY, price, 1);
            } else {
                add(id, id % 2 == 0 ? BUY : SELL, price, 1, OrderType::POST_ONLY);
            }
            cancel(id);
        }
        EXPECT_EQ(book->live_orders(), 0U);
        EXPECT_EQ(book->live_levels(), 0U);
    }

    // Guards experiment 1. The same for levels emptied by trades instead of cancels: 5'000 different prices on each side, one trade at each
    TEST_F(OrderBookTest, TradingThroughManyPricesNeverRunsOut) {
        core::OrderId id = 0;
        for (core::Price price = 1; price <= 5'000; ++price) {
            for (const Side resting : {BUY, SELL}) {
                const Side incoming = resting == BUY ? SELL : BUY;
                add(++id, resting, price, 1);
                ASSERT_EQ(trades(add(++id, incoming, price, 1)).size(), 1U) << "price " << price;
            }
        }
        EXPECT_EQ(book->live_levels(), 0U);
        EXPECT_EQ(book->best_bid(), nullptr);
        EXPECT_EQ(book->best_ask(), nullptr);
    }

    // Guards experiment 1. One order empties two levels and stops halfway through the third, while those levels are being erased from the map
    // The third level becomes the best ask, and an erased price can be used again
    TEST_F(OrderBookTest, SweepErasesLevelsAndTheirPricesWorkAgain) {
        add(1, SELL, 100, 5);
        add(2, SELL, 100, 5);
        add(3, SELL, 101, 5);
        add(4, SELL, 102, 5);
        EXPECT_EQ(trades(add(5, BUY, 102, 17)).size(), 4U);
        EXPECT_EQ(book->live_levels(), 1U);
        ASSERT_NE(book->best_ask(), nullptr);
        EXPECT_EQ(book->best_ask()->price, 102);
        EXPECT_EQ(book->best_ask()->total_quantity, 3U);

        EXPECT_EQ(add(6, SELL, 100, 7).back(), "rested #6 7 @ 100");
        EXPECT_EQ(book->best_ask()->price, 100);
        EXPECT_EQ(book->best_ask()->total_quantity, 7U) << "a fresh level, nothing left over from the old one";
    }

    // Guards fix 1.6. Same idea with only 20 different prices: order IDs and stops never run out
    TEST_F(OrderBookTest, OrderIdsAndStopsNeverRunOut) {
        for (core::OrderId id = 1; id <= 200'000; ++id) {
            const auto price = static_cast<core::Price>(id % 20 + 1);
            if (id % 3 == 0) {
                stop(id, BUY, price, 1);
            } else {
                add(id, BUY, price, 1);
            }
            ASSERT_EQ(cancel(id).back(), "cancelled #" + std::to_string(id) + " 1");
        }
        EXPECT_EQ(book->live_orders(), 0U);
    }

    // Guards fix 1.6. The book remembers its last 1'024 finished IDs. #1 is still known after 1'023 newer ones ('not active'), forgotten after 1'024 ('not found')
    TEST_F(OrderBookTest, ForgetsIdsOnlyAfterTheHistoryWindow) {
        add(1, BUY, 100, 1);
        cancel(1);
        for (core::OrderId id = 2; id <= 1'024; ++id) {
            add(id, BUY, 100, 1);
            cancel(id);
        }
        EXPECT_EQ(cancel(1), (Lines{"rejected #1 reason 6"})) << "1'023 newer IDs";
        add(1'025, BUY, 100, 1);
        cancel(1'025);
        EXPECT_EQ(cancel(1), (Lines{"rejected #1 reason 5"})) << "1'024 newer IDs";
    }

    // Guards fix 1.6. A modify cancels and re-adds the same ID. Forgetting old IDs must not delete the live order
    TEST_F(OrderBookTest, ModifiedOrderSurvivesHistoryEviction) {
        add(1, BUY, 100, 1);
        modify(1, 2, 100); // bigger quantity, so this is a cancel and re-add
        for (core::OrderId id = 2; id <= 2'000; ++id) {
            add(id, BUY, 100, 1);
            cancel(id);
        }
        EXPECT_EQ(cancel(1), (Lines{"cancelled #1 2"}));
    }

    // Guards fix 1.6. Only the real finish counts, not the earlier modify. If the modify counted too, #1 would be forgotten 500 orders too early
    TEST_F(OrderBookTest, ModifyDoesNotShortenTheHistory) {
        add(1, BUY, 100, 1);
        modify(1, 2, 100);
        for (core::OrderId id = 2; id <= 501; ++id) {
            add(id, BUY, 100, 1);
            cancel(id);
        }
        cancel(1); // the real finish
        for (core::OrderId id = 502; id <= 1'524; ++id) { // 1'023 newer IDs
            add(id, BUY, 100, 1);
            cancel(id);
        }
        EXPECT_EQ(cancel(1), (Lines{"rejected #1 reason 6"}));
    }

    // Guards fix 1.1. 60'000 stops, each one setting off the next. Handling each inside the last one overflows the stack, a loop does not
    TEST(OrderBookBigTest, LongStopCascadeDoesNotRecurse) {
        constexpr core::OrderId N = 60'000;
        using BigBook = matching::OrderBook<200'000, 100'000, 262'144, 65'536>;
        auto book = std::make_unique<BigBook>(core::make_symbol("TEST"));
        for (core::OrderId i = 0; i < N; ++i) {
            const auto price = static_cast<core::Price>(1'000 + i);
            book->add_order(2 * i + 1, SELL, price, 1, OrderType::LIMIT, 1, 1);
            book->add_order(2 * i + 2, BUY, 0, 1, OrderType::STOP, 1, 1, price);
        }
        std::size_t trades = 0;
        // ctest gives tests a 64 MB stack on macOS, big enough to hide the recursion. A new thread there only gets 512 KB
        std::thread cascade([&] {
            for (const auto &event : book->add_order(2 * N + 1, BUY, 1'000, 1, OrderType::LIMIT, 1, 1)) {
                trades += event.type == matching::EventType::TRADE ? 1U : 0U;
            }
        });
        cascade.join();
        EXPECT_EQ(trades, N);
    }

    // Two orders of 3 billion at one price add up to 6 billion, more than 32 bits can hold (it used to wrap around to 1.7 billion)
    // The level, the published depth and fill-or-kill must all see the real total
    TEST(OrderBookBigTest, LevelTotalsDoNotOverflow32Bits) {
        auto book = std::make_unique<Book>(core::make_symbol("TEST"));
        book->add_order(1, SELL, 100, 3'000'000'000U, OrderType::LIMIT, 1, 1);
        book->add_order(2, SELL, 100, 3'000'000'000U, OrderType::LIMIT, 1, 1);
        EXPECT_EQ(book->best_ask()->total_quantity, 6'000'000'000ULL);

        std::array<matching::PriceLevelView, 1> depth{};
        ASSERT_EQ(book->copy_levels(SELL, depth), 1U);
        EXPECT_EQ(depth[0].quantity, 6'000'000'000ULL);

        book->add_order(3, BUY, 100, 2'000'000'000U, OrderType::FOK, 1, 1); // was rejected, 2 billion is more than 1.7
        EXPECT_EQ(book->best_ask()->total_quantity, 4'000'000'000ULL);
    }

} // namespace
