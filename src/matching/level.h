
#pragma once

#include "matching/order.h"

namespace Nexus::matching{

    struct alignas(64) Level{
        core::Price price{0};
        std::uint64_t total_quantity{0}; // visible quantity only, this is what the market sees. 64 bit because many 32 bit orders can add up to more than 32 bits
        std::uint32_t order_count{0};
        Order *head{nullptr};
        Order *tail{nullptr};
        std::uint64_t hidden_quantity{0}; // iceberg quantity not showing yet, counted by fill or kill but never published

        void add_order(Order *order) noexcept {

            // initialising the pointers of the order
            order->prev = tail;
            order->next = nullptr;
            order->parent_level = this;

            if (tail != nullptr){
                tail->next = order;
            }
            else{
                head = order; // when tail is null meaning that the queue is empty, hence this order is the first in the queue so we assign head to it
            }            
            tail = order;
            total_quantity += order->display_quantity;
            hidden_quantity += order->hidden_quantity;
            ++order_count;
        };

        void remove_order(Order *order) noexcept {
            if (order->prev != nullptr){
                order->prev->next = order->next;
            }
            else {
                head = order->next; // no previous order meaning that current order is already the head --> we shift head to next node
            }

            if (order->next != nullptr){
                order->next->prev = order->prev;
            }
            else {
                tail = order->prev; // no next pointer meaning that current order is last --> shift tail back
            }

            total_quantity -= order->display_quantity;
            hidden_quantity -= order->hidden_quantity;
            --order_count;

            // removing all pointers from order
            order->prev = nullptr;
            order->next = nullptr;
            order->parent_level = nullptr;
        };

        [[nodiscard]] Order *front() const noexcept { return head; };

        [[nodiscard]] bool is_empty() const noexcept { return head == nullptr; };
    };
};