// What travels through the pipeline's queues
//   dispatcher -> [InboundMessage] -> worker -> [OutboundMessage] -> aggregator

#pragma once

#include <cstdint>
#include <type_traits>

#include "core/types.h"
#include "matching/events.h"
#include "matching/matching_engine.h"

namespace Nexus::pipeline{

    using MessageNumber = std::uint64_t; // counts the orders in the order they came in, across all symbols

    struct InboundMessage {
        matching::InboundOrder order{};
        MessageNumber message_number{0}; // given by the dispatcher, starts at 1
        core::TimeStamp due_time{0}; // when the order should have been sent. Travels along untouched, so the aggregator can work out the latency
        bool stop{false}; // no more orders after this one, the other fields mean nothing
    };

    // One order can cause thousands of events or none at all, so the aggregator has to be told when an order is done
    enum class OutboundKind : std::uint8_t {
        EVENT, // more events of the same order follow
        LAST_EVENT, // the last event of this order
        NO_EVENTS, // the order is done but caused no event (for example a modify that changes nothing)
        WORKER_FINISHED, // this worker has stopped, nothing follows
    };

    struct OutboundMessage { // 104 bytes -> still fits in MacOS cache line size of 128 bytes
        matching::Event event{}; // a copy: the engine's own event buffer is overwritten by the next order
        core::Symbol symbol{}; 
        MessageNumber message_number{0}; 
        core::TimeStamp due_time{0};
        OutboundKind kind{OutboundKind::EVENT};
    };

    // both are copied into SPSC queues
    static_assert(std::is_trivially_copyable_v<InboundMessage>);
    static_assert(std::is_trivially_copyable_v<OutboundMessage>);
}
