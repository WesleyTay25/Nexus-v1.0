// A workload is a list of orders prepared before any timing starts, plus the answers we expect
// WorkloadBuilder also gives every order to the simple reference book, so we know what the engine must produce

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "matching/event_text.h"
#include "matching/matching_engine.h"
#include "support/reference_book.h"

namespace Nexus::bench{

    using matching::InboundOrder;
    using matching::RequestAction;

    // what a request turned out to do, so slow cases can be reported per kind
    // STOP is a stop order being parked. Anything that causes a trade counts as TRADE, including the stops it sets off
    enum class Kind : std::uint8_t { ADD, CANCEL, MODIFY, TRADE, STOP };
    inline constexpr std::array KIND_NAMES{"add", "cancel", "modify", "trade", "stop"};

    // The timed messages are cut into blocks: first `untimed` messages (clock stopped), then `timed` messages (clock running)
    // One sample adds up `per_sample` blocks. Most workloads use blocks of 1000 timed messages and no untimed ones
    // Only sweep and cascade need the untimed part, to put back the orders that the previous one consumed
    struct Blocks{
        std::size_t untimed{0};
        std::size_t timed{1'000};
        std::size_t per_sample{1};

        [[nodiscard]] std::size_t size() const noexcept { return untimed + timed; }
    };

    struct Workload{
        std::string name;
        std::string operation; // what one result counts, for example "cancel + add"
        std::size_t messages_per_operation{1};
        Blocks blocks;

        std::vector<InboundOrder> setup; // brings the book into the state we want, never timed
        std::vector<InboundOrder> messages; // the part we measure
        std::vector<Kind> kinds; // one per message in `messages`

        std::uint64_t hash{0}; // identifies the exact input. Two results may only be compared if this is equal
        std::uint64_t expected_digest{0}; // hash of every event the reference book produced
        std::size_t setup_events{0};
        std::size_t timed_events{0};
        std::size_t live_orders{0}; // resting orders and parked stops when timing starts
        std::size_t live_orders_end{0};
    };

    class WorkloadBuilder{
        public:
        WorkloadBuilder(std::string name, std::string operation, std::size_t messages_per_operation, core::Symbol symbol = core::make_symbol("BENCH"))
        : symbol_(symbol), reference_(symbol_) {
            workload_.name = std::move(name);
            workload_.operation = std::move(operation);
            workload_.messages_per_operation = messages_per_operation;
        }

        // a new order. Returns its ID so it can be cancelled later
        core::OrderId add(core::Side side, core::Price price, core::Quantity quantity, core::OrderType type = core::OrderType::LIMIT){
            const core::OrderId id = ++last_id_;
            send({.action = RequestAction::ADD, .order_id = id, .side = side, .price = price, .quantity = quantity, .order_type = type});
            return id;
        }

        // waits outside the book until something trades at the trigger price. With a limit price it becomes a limit order then, without one a market order
        core::OrderId add_stop(core::Side side, core::Price trigger, core::Quantity quantity, core::Price limit = 0){
            const core::OrderId id = ++last_id_;
            send({.action = RequestAction::ADD, .order_id = id, .side = side, .price = limit, .quantity = quantity,
                .order_type = limit == 0 ? core::OrderType::STOP : core::OrderType::STOP_LIMIT, .trigger_price = trigger});
            return id;
        }

        void cancel(core::OrderId id){
            send({.action = RequestAction::CANCEL, .order_id = id});
        }

        void modify(core::OrderId id, core::Quantity quantity, core::Price price){
            send({.action = RequestAction::MODIFY, .order_id = id, .price = price, .quantity = quantity});
        }

        // everything sent before this is setup, everything after it is measured
        void start_timing(Blocks blocks = {}){
            workload_.blocks = blocks;
            workload_.live_orders = reference_.resting_count() + reference_.parked_count();
            timing_ = true;
        }

        [[nodiscard]] Workload finish(){
            workload_.live_orders_end = reference_.resting_count() + reference_.parked_count();
            return std::move(workload_);
        }

        [[nodiscard]] std::size_t timed_messages() const noexcept { return workload_.messages.size(); }

        // lets a scenario look at the book, for example to find out which orders are still live
        [[nodiscard]] const support::ReferenceBook &book() const noexcept { return reference_; }

        private:
        void send(InboundOrder order){
            order.symbol = symbol_;
            order.timestamp = ++clock_;
            hash_order(order);

            const auto &events = reference_.process(order);
            Kind kind = order.action == RequestAction::ADD ? Kind::ADD :
                order.action == RequestAction::CANCEL ? Kind::CANCEL : Kind::MODIFY;
            if (order.trigger_price != 0) { kind = Kind::STOP; }
            for (const matching::Event &event : events){
                workload_.expected_digest = matching::digest(workload_.expected_digest, event);
                if (event.type == matching::EventType::TRADE) { kind = Kind::TRADE; }
            }

            if (timing_){
                workload_.messages.push_back(order);
                workload_.kinds.push_back(kind);
                workload_.timed_events += events.size();
            }
            else {
                workload_.setup.push_back(order);
                workload_.setup_events += events.size();
            }
        }

        void hash_order(const InboundOrder &order) noexcept {
            const auto mix = [this](auto value) {
                workload_.hash = (workload_.hash ^ static_cast<std::uint64_t>(value)) * 0x9E3779B97F4A7C15ULL;
                workload_.hash ^= workload_.hash >> 32U;
            };
            mix(timing_);
            mix(order.action);
            mix(order.order_id);
            mix(order.side);
            mix(order.price);
            mix(order.quantity);
            mix(order.order_type);
            if (order.trigger_price != 0) { mix(order.trigger_price); }
        }

        core::Symbol symbol_;
        support::ReferenceBook reference_;
        Workload workload_;
        core::OrderId last_id_{0};
        core::TimeStamp clock_{0}; // counts messages, not real time, so the input is identical on every run
        bool timing_{false};
    };
}
