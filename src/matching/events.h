// Event sourcing --> creating a log of events that determine the behaviour of the matching engine
// 1. Crash recovery 2. Audit 3. Decoupling

#pragma once

#include <cstdint>
#include <type_traits>
#include "core/types.h"

namespace Nexus::matching{

    using core::MatchId;
    using core::OrderId;
    using core::OrderType;
    using core::Price;
    using core::Quantity;
    using core::SequenceNumber;
    using core::Side;
    using core::Symbol;
    using core::TimeStamp;
    
    // reasons for order rejection
    enum class ReasonCode: std::uint16_t {
        NONE,
        ZERO_QUANTITY,
        NONPOSITIVE_PRICE,
        BOOK_EMPTY,
        DUPLICATE_ORDER_ID,
        ORDER_NOT_FOUND,
        ORDER_NOT_ACTIVE,
        FOK_INSUFFICIENT_LIQUIDITY,
        POST_ONLY_WOULD_CROSS,
        INVALID_MODIFICATION,
        INVALID_ICEBERG_DISPLAY,
        ORDER_POOL_EXHAUSTED,
        UNKNOWN_SYMBOL,
        STOP_BOOK_FULL,
    };

    enum class EventType: std::uint8_t {
        ORDER_ACCEPTED,
        ORDER_RESTED,
        ORDER_REJECTED,
        ORDER_REDUCED, 
        ORDER_PARTIALLY_FILLED,
        ORDER_FILLED,
        ORDER_CANCELLED,
        TRADE, 
    };

    struct OrderAccepted {
        SequenceNumber sequence_number;
        TimeStamp timestamp;
        OrderId order_id;
        Symbol symbol;
        Side side;
        Price price;
        Quantity quantity;
        OrderType order_type;
    };

    struct OrderRested {
        SequenceNumber sequence_number;
        TimeStamp timestamp;
        OrderId order_id;
        Symbol symbol;
        Side side;
        Price price;
        Quantity quantity;
    };

    struct OrderRejected {
        SequenceNumber sequence_number;
        TimeStamp timestamp;
        OrderId order_id;
        ReasonCode reason_code;     
    };

    struct OrderReduced {
        SequenceNumber sequence_number;
        TimeStamp timestamp;
        OrderId order_id;
        Quantity new_quantity; // everything left, hidden included. For the owner only
        Quantity display_quantity; // the visible part, safe to publish as market data
    };

    struct OrderPartiallyFilled {
        SequenceNumber sequence_number;
        TimeStamp timestamp;
        OrderId order_id;
        Quantity filled_quantity;
        Quantity remaining_quantity;
        Price price;
    };

    struct OrderFilled {
        SequenceNumber sequence_number;
        TimeStamp timestamp;
        OrderId order_id;
        Quantity filled_quantity;
        Price price;       
    };

    struct OrderCancelled {
        SequenceNumber sequence_number;
        TimeStamp timestamp;
        OrderId order_id;
        Quantity cancelled_quantity;       
    };

    struct Trade {
        SequenceNumber sequence_number;
        TimeStamp timestamp;
        MatchId match_id;
        Symbol symbol;
        OrderId buy_order_id;
        OrderId sell_order_id;
        Price price;
        Quantity quantity;
    };

    struct Event {
        EventType type{EventType::ORDER_REJECTED};

        union PayLoad { // picked Union over variant as 1. Variant carries its own discriminator and runs noexception checks (bulkier) 2. Union keeps events trivially copyable
            OrderAccepted order_accepted;
            OrderRested order_rested;
            OrderRejected order_rejected;
            OrderReduced order_reduced;
            OrderPartiallyFilled order_partially_filled;
            OrderFilled order_filled;
            OrderCancelled order_cancelled;
            Trade trade;
        } payload{};

        static Event make(const OrderAccepted &value) noexcept {
            Event event{};
            event.type = EventType::ORDER_ACCEPTED;
            event.payload.order_accepted = value;
            return event;
        };

        static Event make(const OrderRested &value) noexcept {
            Event event{};
            event.type = EventType::ORDER_RESTED;
            event.payload.order_rested = value;
            return event;
        };
        static Event make(const OrderRejected &value) noexcept {
            Event event{};
            event.type = EventType::ORDER_REJECTED;
            event.payload.order_rejected = value;
            return event;
        };
        static Event make(const OrderReduced &value) noexcept {
            Event event{};
            event.type = EventType::ORDER_REDUCED;
            event.payload.order_reduced = value;
            return event;
        };
        static Event make(const OrderPartiallyFilled &value) noexcept {
            Event event{};
            event.type = EventType::ORDER_PARTIALLY_FILLED;
            event.payload.order_partially_filled = value;
            return event;
        };

        static Event make(const OrderFilled &value) noexcept {
            Event event{};
            event.type = EventType::ORDER_FILLED;
            event.payload.order_filled = value;
            return event;
        };
        static Event make(const OrderCancelled &value) noexcept {
            Event event{};
            event.type = EventType::ORDER_CANCELLED;
            event.payload.order_cancelled = value;
            return event;
        };
        static Event make(const Trade &value) noexcept {
            Event event{};
            event.type = EventType::TRADE;
            event.payload.trade = value;
            return event;
        };
    };

    static_assert(std::is_trivially_copyable_v<ReasonCode>);
    static_assert(std::is_trivially_copyable_v<EventType>);
    static_assert(std::is_trivially_copyable_v<OrderAccepted>);
    static_assert(std::is_trivially_copyable_v<OrderRested>);
    static_assert(std::is_trivially_copyable_v<OrderRejected>);
    static_assert(std::is_trivially_copyable_v<OrderReduced>);
    static_assert(std::is_trivially_copyable_v<OrderPartiallyFilled>);
    static_assert(std::is_trivially_copyable_v<OrderFilled>);
    static_assert(std::is_trivially_copyable_v<OrderCancelled>);
    static_assert(std::is_trivially_copyable_v<Trade>);
    static_assert(std::is_trivially_copyable_v<Event>);
};