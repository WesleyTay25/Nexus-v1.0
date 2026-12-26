#pragma once

#include <algorithm>
#include <cstdint>
#include <list>
#include <map>
#include <unordered_map>
#include <vector>

#include "matching/matching_engine.h"

namespace Nexus::support {

    // A second, independent order book written to be obviously correct, not fast:
    // ordinary containers, no pools, no cached best prices. The fuzz test sends the
    // same orders to both and requires identical events. The workload generator
    // also uses it to know which orders are live, so workloads don't change when
    // the real engine is optimised.
    class ReferenceBook {
        using Event = matching::Event;
        using Type = core::OrderType;
        using Reason = matching::ReasonCode;

        public:
        // quantity is everything left, display is the visible part, peak is how much an iceberg shows after each refill
        struct Order {
            core::OrderId id;
            core::Side side;
            core::Price price;
            core::Quantity quantity;
            core::Quantity display;
            core::Quantity peak;
            core::Price trigger;
            Type type;
        };
        using Queue = std::list<Order>;

        explicit ReferenceBook(core::Symbol symbol) : symbol_(symbol) {}

        // the only way in: handles one request and returns its events, like MatchingEngine::process_order
        const std::vector<Event> &process(const matching::InboundOrder &in) {
            out_.clear();
            now_ = in.timestamp;
            switch (in.action) {
                case matching::RequestAction::ADD:
                    add(in);
                    break;
                case matching::RequestAction::CANCEL:
                    cancel(in.order_id);
                    break;
                case matching::RequestAction::MODIFY:
                    modify(in.order_id, in.quantity, in.price);
                    break;
            }
            return out_;
        }

        // read-only views, for the workload generator and the depth check
        [[nodiscard]] bool is_resting(core::OrderId id) const { return resting_.contains(id); }
        [[nodiscard]] const Order *find_resting(core::OrderId id) const {
            const auto it = resting_.find(id);
            return it == resting_.end() ? nullptr : &*it->second;
        }
        [[nodiscard]] std::size_t resting_count() const { return resting_.size(); }
        // stops still waiting for their trigger price
        [[nodiscard]] bool is_parked(core::OrderId id) const {
            return std::any_of(stops_.begin(), stops_.end(), [id](const Order &o) { return o.id == id; });
        }
        [[nodiscard]] std::size_t parked_count() const { return stops_.size(); }
        [[nodiscard]] const std::map<core::Price, Queue> &bids() const { return bids_; }
        [[nodiscard]] const std::map<core::Price, Queue> &asks() const { return asks_; }

        private:
        // small helpers
        static bool is_stop(Type t) { return t == Type::STOP || t == Type::STOP_LIMIT; }
        static bool can_rest(Type t) {
            return t == Type::LIMIT || t == Type::GTC || t == Type::ICEBERG || t == Type::POST_ONLY;
        }

        // all orders on one side, grouped by price, oldest first
        std::map<core::Price, Queue> &book(core::Side side) {
            return side == core::Side::BUY ? bids_ : asks_;
        }
        // the opposite side, the one an order trades against
        static core::Side other(core::Side side) {
            return side == core::Side::BUY ? core::Side::SELL : core::Side::BUY;
        }
        // Best level on a side: highest bid, lowest ask.
        std::map<core::Price, Queue>::iterator best(core::Side side) {
            auto &levels = book(side);
            if (levels.empty()) {
                return levels.end();
            }
            return side == core::Side::BUY ? std::prev(levels.end()) : levels.begin();
        }
        // would an order with this limit trade at this price?
        static bool acceptable(core::Side side, core::Price limit, core::Price price) {
            return side == core::Side::BUY ? price <= limit : price >= limit;
        }
        // would it trade right now, against the best opposite price?
        bool crosses(core::Side side, core::Price limit) {
            const auto level = best(other(side));
            return level != book(other(side)).end() && acceptable(side, limit, level->first);
        }

        // one rejection event
        void reject(core::OrderId id, Reason reason) {
            out_.push_back(Event::make(matching::OrderRejected{++seq_, now_, id, reason}));
        }
        // why an ID can't be found: finished already, or never seen
        Reason missing(core::OrderId id) const {
            return known_.contains(id) ? Reason::ORDER_NOT_ACTIVE : Reason::ORDER_NOT_FOUND;
        }

        // new order: check it, accept it, match it, and only then fire any stops
        void add(const matching::InboundOrder &in) {
            const Type t = in.order_type;
            if (in.quantity == 0) {
                return reject(in.order_id, Reason::ZERO_QUANTITY);
            }
            if (known_.contains(in.order_id)) {
                return reject(in.order_id, Reason::DUPLICATE_ORDER_ID);
            }
            if (t != Type::MARKET && t != Type::STOP && in.price <= 0) {
                return reject(in.order_id, Reason::NONPOSITIVE_PRICE);
            }
            if (is_stop(t) && in.trigger_price <= 0) {
                return reject(in.order_id, Reason::NONPOSITIVE_PRICE);
            }
            if (t == Type::ICEBERG && (in.display_quantity == 0 || in.display_quantity > in.quantity)) {
                return reject(in.order_id, Reason::INVALID_ICEBERG_DISPLAY);
            }
            if (t == Type::MARKET && book(other(in.side)).empty()) {
                return reject(in.order_id, Reason::BOOK_EMPTY);
            }
            if (t == Type::POST_ONLY && crosses(in.side, in.price)) {
                return reject(in.order_id, Reason::POST_ONLY_WOULD_CROSS);
            }
            // adds up everything reachable, hidden iceberg quantity included
            if (t == Type::FOK) {
                std::uint64_t available = 0;
                for (const auto &[price, queue] : book(other(in.side))) {
                    if (acceptable(in.side, in.price, price)) {
                        for (const auto &order : queue) {
                            available += order.quantity;
                        }
                    }
                }
                if (available < in.quantity) {
                    return reject(in.order_id, Reason::FOK_INSUFFICIENT_LIQUIDITY);
                }
            }

            known_.emplace(in.order_id, true);
            accept_and_run({in.order_id, in.side, in.price, in.quantity, 0,
                t == Type::ICEBERG ? in.display_quantity : 0U, in.trigger_price, t});
            fire_stops();
        }

        // the order is either resting in the book or waiting as a stop
        void cancel(core::OrderId id) {
            if (const auto it = resting_.find(id); it != resting_.end()) {
                cancelled(id, it->second->quantity);
                remove(it->second);
                return;
            }
            const auto stop =
                std::find_if(stops_.begin(), stops_.end(), [id](const Order &o) { return o.id == id; });
            if (stop == stops_.end()) {
                return reject(id, missing(id));
            }
            cancelled(id, stop->quantity);
            stops_.erase(stop);
        }

        // same price and smaller: reduce in place and keep the queue position. Anything else: cancel and re-add at the back
        void modify(core::OrderId id, core::Quantity quantity, core::Price price) {
            const auto it = resting_.find(id);
            if (it == resting_.end()) {
                const bool parked =
                    std::any_of(stops_.begin(), stops_.end(), [id](const Order &o) { return o.id == id; });
                return reject(id, parked ? Reason::INVALID_MODIFICATION : missing(id));
            }
            if (quantity == 0) {
                return reject(id, Reason::ZERO_QUANTITY);
            }
            if (price <= 0) {
                return reject(id, Reason::NONPOSITIVE_PRICE);
            }

            Order &order = *it->second;
            if (price == order.price && quantity == order.quantity) {
                return;
            }
            if (price == order.price && quantity < order.quantity) {
                order.quantity = quantity;
                order.display = std::min(order.display, quantity);
                out_.push_back(
                    Event::make(matching::OrderReduced{++seq_, now_, id, quantity, order.display}));
                return;
            }
            if (order.type == Type::POST_ONLY && crosses(order.side, price)) {
                return reject(id, Reason::POST_ONLY_WOULD_CROSS);
            }

            Order replacement = order;
            cancelled(id, order.quantity);
            remove(it->second);
            replacement.quantity = quantity;
            replacement.price = price;
            accept_and_run(replacement);
            fire_stops();
        }

        // stops are put aside, everything else goes straight to matching
        void accept_and_run(Order order) {
            out_.push_back(Event::make(matching::OrderAccepted{++seq_, now_, order.id, symbol_, order.side,
                order.type == Type::STOP ? order.trigger : order.price, order.quantity, order.type}));
            if (is_stop(order.type)) {
                stops_.push_back(order);
                return;
            }
            run(order);
        }

        // the matching loop: trade with the oldest order at the best price until done, then rest or cancel what is left
        void run(Order taker) {
            const core::Quantity start = taker.quantity;
            core::Price last = 0;
            while (taker.quantity > 0) {
                auto level = best(other(taker.side));
                if (level == book(other(taker.side)).end()) {
                    break;
                }
                if (taker.type != Type::MARKET && !acceptable(taker.side, taker.price, level->first)) {
                    break;
                }

                Order &maker = level->second.front();
                const core::Quantity quantity = std::min(taker.quantity, maker.display);
                last = last_trade_ = maker.price;
                taker.quantity -= quantity;
                maker.quantity -= quantity;
                maker.display -= quantity;

                const bool buying = taker.side == core::Side::BUY;
                out_.push_back(Event::make(matching::Trade{++seq_, now_, ++matches_, symbol_,
                    buying ? taker.id : maker.id, buying ? maker.id : taker.id, maker.price, quantity}));
                filled(maker, quantity, maker.price);

                if (maker.quantity == 0) {
                    remove(level->second.begin());
                } else if (maker.display == 0) { // iceberg: refill, go to the back
                    maker.display = std::min(maker.quantity, maker.peak);
                    rested(maker);
                    level->second.splice(level->second.end(), level->second, level->second.begin());
                }
            }

            if (taker.quantity < start) {
                filled(taker, start - taker.quantity, last);
            }
            if (taker.quantity == 0) {
                return;
            }
            if (!can_rest(taker.type)) {
                return cancelled(taker.id, taker.quantity);
            }

            taker.display =
                taker.type == Type::ICEBERG ? std::min(taker.quantity, taker.peak) : taker.quantity;
            auto &queue = book(taker.side)[taker.price];
            queue.push_back(taker);
            resting_[taker.id] = std::prev(queue.end());
            rested(taker);
        }

        // one stop at a time until none is ready: lowest buy trigger first, then highest sell trigger
        // each stop finishes completely before the next is picked, because its trades can change the last price
        void fire_stops() {
            while (last_trade_ != 0) {
                auto pick = stops_.end();
                for (auto it = stops_.begin(); it != stops_.end(); ++it) {
                    if (it->side == core::Side::BUY && it->trigger <= last_trade_ &&
                        (pick == stops_.end() || it->trigger < pick->trigger)) {
                        pick = it;
                    }
                }
                if (pick == stops_.end()) {
                    for (auto it = stops_.begin(); it != stops_.end(); ++it) {
                        if (it->side == core::Side::SELL && it->trigger >= last_trade_ &&
                            (pick == stops_.end() || it->trigger > pick->trigger)) {
                            pick = it;
                        }
                    }
                }
                if (pick == stops_.end()) {
                    return;
                }
                Order order = *pick;
                stops_.erase(pick);
                order.type = order.type == Type::STOP ? Type::MARKET : Type::LIMIT;
                run(order);
            }
        }

        // take an order out of the book, and drop its price level if that was the last one
        void remove(Queue::iterator order) {
            const core::Side side = order->side;
            const core::Price price = order->price;
            resting_.erase(order->id);
            auto &levels = book(side);
            const auto level = levels.find(price);
            level->second.erase(order);
            if (level->second.empty()) {
                levels.erase(level);
            }
        }

        // the last three each add one event
        void rested(const Order &o) {
            out_.push_back(
                Event::make(matching::OrderRested{++seq_, now_, o.id, symbol_, o.side, o.price, o.display}));
        }
        void cancelled(core::OrderId id, core::Quantity quantity) {
            out_.push_back(Event::make(matching::OrderCancelled{++seq_, now_, id, quantity}));
        }
        void filled(const Order &o, core::Quantity quantity, core::Price price) {
            if (o.quantity == 0) {
                out_.push_back(Event::make(matching::OrderFilled{++seq_, now_, o.id, quantity, price}));
            } else {
                out_.push_back(Event::make(
                    matching::OrderPartiallyFilled{++seq_, now_, o.id, quantity, o.quantity, price}));
            }
        }

        core::Symbol symbol_;
        std::map<core::Price, Queue> bids_;
        std::map<core::Price, Queue> asks_;
        // stops waiting for their trigger, in arrival order
        std::vector<Order> stops_;
        // order ID -> where it rests, for cancel and modify
        std::unordered_map<core::OrderId, Queue::iterator> resting_;
        // every ID ever accepted, never forgotten
        std::unordered_map<core::OrderId, bool> known_;
        std::vector<Event> out_;
        core::TimeStamp now_{0};
        core::SequenceNumber seq_{0};
        core::MatchId matches_{0};
        core::Price last_trade_{0};
    };

} // namespace Nexus::support
