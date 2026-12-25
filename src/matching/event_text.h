// Turns events into readable text, for the demo and test failures. Allocates strings, so never use it on the hot path

#pragma once

#include <string>

#include "matching/events.h"

namespace Nexus::matching{

    // one line per event. The payload is a union, so only read the member that matches event.type
    inline std::string to_string(const Event &event) {
        const auto &payload = event.payload;
        const auto text = [](auto value) { return std::to_string(value); };

        switch (event.type) {
            case EventType::ORDER_ACCEPTED: {
                const auto &accepted = payload.order_accepted;
                return "accepted #" + text(accepted.order_id) + " quantity " + text(accepted.quantity) +
                    " @ " + text(accepted.price) + " type " + text(static_cast<int>(accepted.order_type));
            }
            case EventType::ORDER_RESTED: {
                const auto &rested = payload.order_rested;
                return "rested #" + text(rested.order_id) + " " + text(rested.quantity) + " @ " + text(rested.price);
            }
            case EventType::ORDER_REJECTED: {
                const auto &rejected = payload.order_rejected;
                return "rejected #" + text(rejected.order_id) + " reason " + text(static_cast<int>(rejected.reason_code));
            }
            case EventType::ORDER_REDUCED: {
                const auto &reduced = payload.order_reduced;
                return "reduced #" + text(reduced.order_id) + " to " + text(reduced.new_quantity);
            }
            case EventType::ORDER_PARTIALLY_FILLED: {
                const auto &partial = payload.order_partially_filled;
                return "part-filled #" + text(partial.order_id) + " " + text(partial.filled_quantity) +
                    " @ " + text(partial.price) + ", " + text(partial.remaining_quantity) + " left";
            }
            case EventType::ORDER_FILLED: {
                const auto &filled = payload.order_filled;
                return "filled #" + text(filled.order_id) + " " + text(filled.filled_quantity) + " @ " + text(filled.price);
            }
            case EventType::ORDER_CANCELLED: {
                const auto &cancelled = payload.order_cancelled;
                return "cancelled #" + text(cancelled.order_id) + " " + text(cancelled.cancelled_quantity);
            }
            case EventType::TRADE: {
                const auto &trade = payload.trade;
                return "trade buy #" + text(trade.buy_order_id) + " sell #" + text(trade.sell_order_id) + " " +
                    text(trade.quantity) + " @ " + text(trade.price) + " match " + text(trade.match_id);
            }
        }
        return "unknown event";
    }
}
