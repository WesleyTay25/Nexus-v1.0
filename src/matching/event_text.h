// Two ways to look at an event outside the engine: readable text, and a hash for comparing runs

#pragma once

#include <cstdint>
#include <string>

#include "matching/events.h"

namespace Nexus::matching{

    // One line per event, for the demo and test failures. Allocates strings, so never use it on the hot path
    // The payload is a union, so only read the member that matches event.type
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
                return "reduced #" + text(reduced.order_id) + " to " + text(reduced.new_quantity) +
                    " showing " + text(reduced.display_quantity);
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

    // Folds an event into a running hash, so two runs can be compared by one number
    // Timestamps are left out on purpose: the same orders must give the same digest however long they took
    // The symbol is left out too, engine_test checks that separately
    inline std::uint64_t digest(std::uint64_t hash, const Event &event) noexcept {
        const auto mix = [&hash](auto value) {
            hash = (hash ^ static_cast<std::uint64_t>(value)) * 0x9E3779B97F4A7C15ULL;
            hash ^= hash >> 32U;
        };
        const auto &payload = event.payload;

        mix(event.type);
        switch (event.type) {
            case EventType::ORDER_ACCEPTED:
                mix(payload.order_accepted.sequence_number);
                mix(payload.order_accepted.order_id);
                mix(payload.order_accepted.price);
                mix(payload.order_accepted.quantity);
                mix(payload.order_accepted.side);
                mix(payload.order_accepted.order_type);
                break;
            case EventType::ORDER_RESTED:
                mix(payload.order_rested.sequence_number);
                mix(payload.order_rested.order_id);
                mix(payload.order_rested.price);
                mix(payload.order_rested.quantity);
                mix(payload.order_rested.side);
                break;
            case EventType::ORDER_REJECTED:
                mix(payload.order_rejected.sequence_number);
                mix(payload.order_rejected.order_id);
                mix(payload.order_rejected.reason_code);
                break;
            case EventType::ORDER_REDUCED:
                mix(payload.order_reduced.sequence_number);
                mix(payload.order_reduced.order_id);
                mix(payload.order_reduced.new_quantity);
                mix(payload.order_reduced.display_quantity);
                break;
            case EventType::ORDER_PARTIALLY_FILLED:
                mix(payload.order_partially_filled.sequence_number);
                mix(payload.order_partially_filled.order_id);
                mix(payload.order_partially_filled.filled_quantity);
                mix(payload.order_partially_filled.remaining_quantity);
                mix(payload.order_partially_filled.price);
                break;
            case EventType::ORDER_FILLED:
                mix(payload.order_filled.sequence_number);
                mix(payload.order_filled.order_id);
                mix(payload.order_filled.filled_quantity);
                mix(payload.order_filled.price);
                break;
            case EventType::ORDER_CANCELLED:
                mix(payload.order_cancelled.sequence_number);
                mix(payload.order_cancelled.order_id);
                mix(payload.order_cancelled.cancelled_quantity);
                break;
            case EventType::TRADE:
                mix(payload.trade.sequence_number);
                mix(payload.trade.match_id);
                mix(payload.trade.buy_order_id);
                mix(payload.trade.sell_order_id);
                mix(payload.trade.price);
                mix(payload.trade.quantity);
                break;
        }
        return hash;
    }
}
