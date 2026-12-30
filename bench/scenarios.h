// The situations we measure. Each function builds one workload

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "bench/workload.h"
#include "support/rng.h"

namespace Nexus::bench{

    // must equal the engine's RetiredHistoryCapacity (bench_main.cpp uses this constant for both)
    inline constexpr std::size_t HISTORY = 65'536;

    // Prices are in ticks. Bids rest at TOP_BID and below, asks at TOP_BID + 1 and above
    inline constexpr core::Price TOP_BID = 100'000;

    // ------------------ HELPERS ------------------------------

    // 1000 resting bids over 50 prices, starting `below` ticks under TOP_BID, so the engine is never working on an empty book
    inline void add_background_bids(WorkloadBuilder &builder, core::Price below){
        for (int i = 0; i < 1'000; ++i){
            builder.add(core::Side::BUY, TOP_BID - below - i % 50, 10);
        }
    }

    // Finish enough orders to fill the ID history. A book that has been running for a while is always in this state,
    // and every finished order costs a little more from then on. Uses a price that already has orders, so no level is created or emptied
    inline void fill_history(WorkloadBuilder &builder, core::Price price){
        for (std::size_t i = 0; i < HISTORY; ++i){
            builder.cancel(builder.add(core::Side::BUY, price, 10));
        }
    }

    // Picks a random live order and takes it off the list. IDs of orders that have already finished are thrown away on the way
    inline const support::ReferenceBook::Order *take_live(const WorkloadBuilder &builder, std::vector<core::OrderId> &ids, support::Rng &rng){
        while (!ids.empty()){
            std::swap(ids[rng.below(ids.size())], ids.back());
            const core::OrderId id = ids.back();
            ids.pop_back();
            if (const auto *order = builder.book().find_resting(id)) { return order; }
        }
        return nullptr;
    }

    // ------------------ SCENARIOS ------------------------------

    // Experiment 1. The market has fallen through `old_prices` prices, which are all empty now. Add an order at the best price and cancel it again
    // Stays below 26,666 prices per side: versions before experiment 1 abort there, and we want to compare with them
    inline Workload make_drift(std::size_t old_prices){
        WorkloadBuilder builder("drift-" + std::to_string(old_prices), "add + cancel", 2);
        add_background_bids(builder, 1);
        fill_history(builder, TOP_BID - 1);

        // Use every old price once. All 25,000 can't be live together (LevelCapacity is 10,000), so go 5,000 at a time
        // Cancelling from the lowest price up means the best level only empties once per group, which keeps the setup fast
        constexpr std::size_t GROUP = 5'000;
        std::vector<core::OrderId> ids;
        for (std::size_t done = 0; done < old_prices; done += GROUP){
            ids.clear();
            for (std::size_t i = done; i < std::min(done + GROUP, old_prices); ++i){
                ids.push_back(builder.add(core::Side::BUY, TOP_BID + 1 + static_cast<core::Price>(i), 10));
            }
            for (const core::OrderId id : ids) { builder.cancel(id); }
        }

        // slow cases get fewer orders, otherwise 25,000 old prices would take minutes
        const std::size_t batch = old_prices >= 10'000 ? 100 : 1'000;
        const std::size_t samples = old_prices >= 10'000 ? 20 : 50;
        builder.start_timing({.timed = batch});
        for (std::size_t i = 0; i < batch * samples / 2; ++i){
            builder.cancel(builder.add(core::Side::BUY, TOP_BID, 10));
        }
        return builder.finish();
    }

    // Experiment 1, the other side of the story. The best bid walks up and down over the same 5 prices
    // Every move empties one level and fills another, so its map entry is erased and inserted each time. Before experiment 1 the entry stayed and was used again
    // moving = false sends the same messages with the price standing still. That is the baseline: the only difference is the movement
    inline Workload make_bounce(bool moving){
        WorkloadBuilder builder(moving ? "bounce-5" : "bounce-1", "add + cancel", 2);
        add_background_bids(builder, 5);
        fill_history(builder, TOP_BID - 5);

        constexpr std::array<core::Price, 8> PATH{0, 1, 2, 3, 4, 3, 2, 1};
        const auto price = [&](std::size_t step) { return TOP_BID - 4 + (moving ? PATH[step % PATH.size()] : 0); };
        core::OrderId previous = builder.add(core::Side::BUY, price(0), 10);
        builder.start_timing();
        for (std::size_t step = 1; step <= 50'000; ++step){
            const core::OrderId next = builder.add(core::Side::BUY, price(step), 10);
            builder.cancel(previous);
            previous = next;
        }
        return builder.finish();
    }

    // Experiment 1. One buy order trades through `levels` price levels with one order each
    // Putting those levels back is not timed. One sweep of 1 level is about as short as a clock tick, so many sweeps are added up per sample
    inline Workload make_sweep(std::size_t levels){
        WorkloadBuilder builder("sweep-" + std::to_string(levels), "sweep", 1);
        add_background_bids(builder, 0);
        for (int i = 0; i < 1'000; ++i){ // asks behind the ones we sweep, never touched
            builder.add(core::Side::SELL, TOP_BID + 200 + i % 50, 10);
        }
        fill_history(builder, TOP_BID);

        const std::size_t sweeps_per_sample = levels >= 100 ? 20 : levels >= 10 ? 100 : 1'000;
        builder.start_timing({.untimed = levels, .timed = 1, .per_sample = sweeps_per_sample});
        for (std::size_t sweep = 0; sweep < 50 * sweeps_per_sample; ++sweep){
            for (std::size_t level = 1; level <= levels; ++level){
                builder.add(core::Side::SELL, TOP_BID + static_cast<core::Price>(level), 10);
            }
            builder.add(core::Side::BUY, TOP_BID + static_cast<core::Price>(levels), static_cast<core::Quantity>(10 * levels));
        }
        return builder.finish();
    }

    // Experiments 2 to 5. `live` resting orders over 200 prices. Cancel a random one and add a new one, so the size never changes
    // book: the book has just started and its ID history never fills. book-full: the history is full, so every cancel also forgets the oldest ID
    inline Workload make_book(std::size_t live, bool full){
        WorkloadBuilder builder((full ? "book-full-" : "book-") + std::to_string(live), "cancel + add", 2);
        support::Rng rng(1);

        const auto add_random = [&] {
            const auto distance = static_cast<core::Price>(rng.below(100));
            return rng.percent(50) ? builder.add(core::Side::BUY, TOP_BID - distance, 10)
                                   : builder.add(core::Side::SELL, TOP_BID + 1 + distance, 10);
        };
        std::vector<core::OrderId> ids(live);
        const auto replace_random = [&] {
            core::OrderId &id = ids[rng.below(live)];
            builder.cancel(id);
            id = add_random();
        };

        for (core::OrderId &id : ids) { id = add_random(); }
        if (full){
            for (std::size_t i = 0; i < HISTORY; ++i) { replace_random(); }
        }

        builder.start_timing();
        for (int i = 0; i < 60'000; ++i) { replace_random(); } // stays below HISTORY, so without `full` it really never fills
        return builder.finish();
    }

    // Everything together, closest to normal trading: about 44% new orders, 41% cancels, 5% modifies and 10% orders that want to trade,
    // around a price that slowly moves at random. These shares are our own choice, not taken from real market data
    inline Workload make_mixed(std::size_t live = 10'000, std::size_t timed = 200'000){
        WorkloadBuilder builder("mixed", "message", 1);
        support::Rng rng(1);
        core::Price mid = TOP_BID;
        std::vector<core::OrderId> ids; // may contain orders that have traded in the meantime

        // most orders are close to the best price: picking a random limit first makes small distances more likely
        const auto distance = [&] { return 1 + static_cast<core::Price>(rng.below(1 + rng.below(50))); };
        const auto quantity = [&] { return static_cast<core::Quantity>(rng.between(1, 100)); };
        const auto add_passive = [&] {
            const bool buy = rng.percent(50);
            ids.push_back(builder.add(buy ? core::Side::BUY : core::Side::SELL, buy ? mid - distance() : mid + distance(), quantity()));
        };
        const auto step = [&] {
            if (rng.below(64) == 0) { mid += rng.percent(50) ? 1 : -1; }

            const auto roll = rng.below(100);
            if (roll < 10){ // reaches 3 ticks past the middle, so it usually trades. IOC cancels what is left, a limit order rests
                const bool buy = rng.percent(50);
                const core::OrderType type = rng.percent(50) ? core::OrderType::IOC : core::OrderType::LIMIT;
                ids.push_back(builder.add(buy ? core::Side::BUY : core::Side::SELL, buy ? mid + 3 : mid - 3, 2 * quantity(), type));
                return;
            }
            if (roll < 15){ // half make the order smaller, half move it to a new price
                if (const auto *order = take_live(builder, ids, rng)){
                    const auto [id, side, price, left] = std::tuple{order->id, order->side, order->price, order->quantity};
                    ids.push_back(id);
                    if (left > 1 && rng.percent(50)) { builder.modify(id, left / 2, price); }
                    else { builder.modify(id, quantity(), side == core::Side::BUY ? mid - distance() : mid + distance()); }
                    return;
                }
            }
            // the rest keeps the book near its target size
            if (builder.book().resting_count() >= live){
                if (const auto *order = take_live(builder, ids, rng)){
                    builder.cancel(order->id);
                    return;
                }
            }
            add_passive();
        };

        while (builder.book().resting_count() < live) { add_passive(); }
        for (int i = 0; i < 300'000; ++i) { step(); } // long enough to fill the ID history
        builder.start_timing();
        for (std::size_t i = 0; i < timed; ++i) { step(); }
        return builder.finish();
    }

    // `parked` stop orders are waiting over 200 trigger prices and none of them fires. Cancel a random one and add a new one
    inline Workload make_stops(std::size_t parked){
        WorkloadBuilder builder("stop-cancel-" + std::to_string(parked), "cancel + add", 2);
        support::Rng rng(1);
        add_background_bids(builder, 0);
        fill_history(builder, TOP_BID);

        const auto add_random = [&] {
            const auto distance = static_cast<core::Price>(1 + rng.below(100));
            return rng.percent(50) ? builder.add_stop(core::Side::BUY, TOP_BID + distance, 10)
                                   : builder.add_stop(core::Side::SELL, TOP_BID - distance, 10);
        };
        std::vector<core::OrderId> ids(parked);
        for (core::OrderId &id : ids) { id = add_random(); }

        builder.start_timing();
        for (int i = 0; i < 20'000; ++i){
            core::OrderId &id = ids[rng.below(parked)];
            builder.cancel(id);
            id = add_random();
        }
        return builder.finish();
    }

    // A chain reaction: one buy order trades, which sets off a stop, whose trade sets off the next one, and so on, `stops` times
    // Everything happens inside one message, so this is how long the book can be blocked by a single order
    inline Workload make_cascade(std::size_t stops){
        WorkloadBuilder builder("cascade-" + std::to_string(stops), "cascade", 1);
        add_background_bids(builder, 0);
        for (int i = 0; i < 1'000; ++i){ // asks behind the ones the cascade uses, never touched
            builder.add(core::Side::SELL, TOP_BID + 200 + i % 50, 10);
        }
        fill_history(builder, TOP_BID);

        const std::size_t per_sample = stops >= 100 ? 20 : stops >= 10 ? 100 : 1'000;
        builder.start_timing({.untimed = 2 * stops + 3, .timed = 1, .per_sample = per_sample});
        for (std::size_t i = 0; i < 50 * per_sample; ++i){
            // a trade at TOP_BID first: the last cascade left the last trade price high, and new stops would fire at once
            builder.add(core::Side::BUY, TOP_BID, 10);
            builder.add(core::Side::SELL, TOP_BID, 10);
            // stop number n waits for a trade at price n and then buys at price n + 1
            for (std::size_t n = 1; n <= stops + 1; ++n) { builder.add(core::Side::SELL, TOP_BID + static_cast<core::Price>(n), 10); }
            for (std::size_t n = 1; n <= stops; ++n) { builder.add_stop(core::Side::BUY, TOP_BID + static_cast<core::Price>(n), 10); }
            builder.add(core::Side::BUY, TOP_BID + 1, 10); // the timed message
        }
        return builder.finish();
    }

    // Like `mixed`, but with far more cancelling, as in real markets: about 95% of the orders that rest in the book are cancelled and only 5% trade
    //   SEC, "Equity Market Speed and Relative Order Placement" (2014): about 10 cancels per trade at the best price, 79 to 117 further away
    //   arXiv 2606.01183, a matching engine paper: 95% of regular orders are cancelled in its (also synthetic) workload
    // Both sources say nothing about stop orders, so 500 waiting stops and 2% of the messages are our own choice, like the share of modifies (5%)
    // The pipeline benchmark builds one per symbol, each with its own seed so they don't all do the same thing at the same time
    inline Workload make_market(std::size_t live = 10'000, std::size_t parked = 500, std::size_t timed = 200'000,
        core::Symbol symbol = core::make_symbol("BENCH"), std::uint64_t seed = 1){
        WorkloadBuilder builder("market", "message", 1, symbol);
        support::Rng rng(seed);
        core::Price mid = TOP_BID; // bids at mid and below, asks at mid + 1 and above
        std::vector<core::OrderId> ids;
        std::vector<core::OrderId> stop_ids; // may contain stops that have fired in the meantime

        const auto side = [&] { return rng.percent(50) ? core::Side::BUY : core::Side::SELL; };
        const auto quantity = [&] { return static_cast<core::Quantity>(rng.between(1, 100)); };
        // never crosses, and most orders are close to the best price (same idea as in mixed)
        const auto passive_price = [&](core::Side s) {
            const auto distance = static_cast<core::Price>(rng.below(1 + rng.below(50)));
            return s == core::Side::BUY ? mid - distance : mid + 1 + distance;
        };
        const auto add_passive = [&] {
            const core::Side s = side();
            ids.push_back(builder.add(s, passive_price(s), quantity()));
        };
        // half stop orders, half stop limit orders, 1 to 30 ticks away from the market
        const auto add_stop = [&] {
            const core::Side s = side();
            const auto distance = static_cast<core::Price>(rng.between(1, 30));
            const core::Price trigger = s == core::Side::BUY ? mid + 1 + distance : mid - distance;
            const core::Price limit = s == core::Side::BUY ? trigger + 2 : trigger - 2;
            stop_ids.push_back(builder.add_stop(s, trigger, quantity(), rng.percent(50) ? limit : 0));
        };
        // The price moves by one tick. Whoever still has an order on the wrong side of it cancels first, so many cancels arrive at once
        const auto move_price = [&] {
            const bool up = rng.percent(50);
            mid += up ? 1 : -1;
            std::vector<core::OrderId> late;
            for (const auto &[price, queue] : up ? builder.book().asks() : builder.book().bids()){
                if (up ? price > mid : price <= mid) { continue; }
                for (const auto &order : queue) { late.push_back(order.id); }
            }
            for (const core::OrderId id : late) { builder.cancel(id); }
        };
        const auto step = [&] {
            if (rng.below(2'000) == 0) { move_price(); }

            const auto roll = rng.below(1'000);
            if (roll < 20){ // orders that want to trade: half market orders, half IOC
                const core::Side s = side();
                if (rng.percent(50)) { builder.add(s, 0, quantity(), core::OrderType::MARKET); }
                else { builder.add(s, s == core::Side::BUY ? mid + 3 : mid - 2, quantity(), core::OrderType::IOC); }
                return;
            }
            if (roll < 40){ // stop orders: keep about `parked` of them waiting
                if (builder.book().parked_count() < parked) { return add_stop(); }
                while (!stop_ids.empty()){
                    std::swap(stop_ids[rng.below(stop_ids.size())], stop_ids.back());
                    const core::OrderId id = stop_ids.back();
                    stop_ids.pop_back();
                    if (builder.book().is_parked(id)) { return builder.cancel(id); }
                }
            }
            if (roll < 90){ // half make the order smaller, half move it to a new price
                if (const auto *order = take_live(builder, ids, rng)){
                    const auto [id, s, price, left] = std::tuple{order->id, order->side, order->price, order->quantity};
                    ids.push_back(id);
                    if (left > 1 && rng.percent(50)) { builder.modify(id, left / 2, price); }
                    else { builder.modify(id, quantity(), passive_price(s)); }
                    return;
                }
            }
            // the rest keeps the book near its target size
            if (builder.book().resting_count() >= live){
                if (const auto *order = take_live(builder, ids, rng)) { return builder.cancel(order->id); }
            }
            add_passive();
        };

        while (builder.book().resting_count() < live) { add_passive(); }
        while (builder.book().parked_count() < parked) { add_stop(); }
        for (int i = 0; i < 300'000; ++i) { step(); } // long enough to fill the ID history
        builder.start_timing();
        while (builder.timed_messages() < timed) { step(); }
        return builder.finish();
    }

    // Everything the full benchmark runs, in the order of the report and with names that match its headings, so a single one can be built without the rest
    struct Scenario{
        std::string name;
        Workload (*make)();
    };

    inline std::vector<Scenario> all_scenarios(){
        return {
            {"market", [] { return make_market(); }},
            {"mixed", [] { return make_mixed(); }},
            {"book-1000", [] { return make_book(1'000, false); }},
            {"book-10000", [] { return make_book(10'000, false); }},
            {"book-100000", [] { return make_book(100'000, false); }},
            {"book-300000", [] { return make_book(300'000, false); }},
            {"book-full-1000", [] { return make_book(1'000, true); }},
            {"book-full-10000", [] { return make_book(10'000, true); }},
            {"book-full-100000", [] { return make_book(100'000, true); }},
            {"book-full-300000", [] { return make_book(300'000, true); }},
            {"sweep-1", [] { return make_sweep(1); }},
            {"sweep-10", [] { return make_sweep(10); }},
            {"sweep-100", [] { return make_sweep(100); }},
            {"cascade-1", [] { return make_cascade(1); }},
            {"cascade-10", [] { return make_cascade(10); }},
            {"cascade-100", [] { return make_cascade(100); }},
            {"stop-cancel-1000", [] { return make_stops(1'000); }},
            {"stop-cancel-10000", [] { return make_stops(10'000); }},
            {"drift-0", [] { return make_drift(0); }},
            {"drift-100", [] { return make_drift(100); }},
            {"drift-1000", [] { return make_drift(1'000); }},
            {"drift-10000", [] { return make_drift(10'000); }},
            {"drift-25000", [] { return make_drift(25'000); }},
            {"bounce-1", [] { return make_bounce(false); }},
            {"bounce-5", [] { return make_bounce(true); }},
        };
    }
}
