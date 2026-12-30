// Order matching decides using price priority and time priority
// Each price level also has a FIFO queue of orders along with order count and number of shares
// We need O(1) dequeue and enqueue for time priority orders
// We also need O(1) deletion if client wants to cancel order (by OrderId) --> hashmap

#pragma once
#include <cstddef>
#include <type_traits>
#include "core/types.h"

// we save branch condition by not having to check whether side is a iceberg 
// we decide not to use polymorphism and virtual functions to avoid vtable lookups and cache misses, instead we use a simple struct with all the data members
namespace Nexus::matching{

    struct Level;

    // IMPT: Take note on how the memory would be compacted and fit in a cache line
    // For a 64 byte cache line hardware like x86, this would matter a lot more because we would want to keep our "hot" fields within the first 64 bytes (first cache line)
    // So the ordering of field declaration/initilisation matters
    // Experiment 3: no alignas, so an order takes 96 bytes instead of 128 and more of them fit in the cache
    // The downside is that some orders now start in one cache line and end in the next
    struct Order{
        core::OrderId id{0};
        core::Side side{core::Side::BUY};
        core::Price price{0}; // limit price, market price as no limit 
        core::Quantity quantity{0}; // number of shares
        core::Quantity original_quantity{0}; // used for partial fills
        core::Quantity display_quantity{0}; // used for iceberg orders to display only a portion 
        core::Quantity hidden_quantity{0}; 
        core::Quantity peak_quantity{0}; // the amount of shares replenished to display quantity
        core::TimeStamp timestamp{0}; // logical clock time
        core::OrderType type{core::OrderType::LIMIT};
        core::OrderStatus status{core::OrderStatus::NEW};
        core::ParticipantId participant_id{0};
        core::Price trigger_price{0}; // used for stop and stop limit orders

        // for linked list, every order is linked to another order of the same price level
        Order *prev{nullptr}; 
        Order *next{nullptr}; 
        Level *parent_level{nullptr}; // pointer to the price level this order belongs to

        [[nodiscard]] bool is_stop_order() const noexcept {
            return type == core::OrderType::STOP || type == core::OrderType::STOP_LIMIT;
        };
    };

    static_assert(sizeof(Order) == 96, "Orders are packed next to each other, so every extra byte is paid for by all of them");
    static_assert(std::is_standard_layout_v<Order>); // ensures that compiler doesnt secretly add a vtable pointer
};