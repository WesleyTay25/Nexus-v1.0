// Middle stage: matches the orders of its own symbols and sends the resulting events to the aggregator. Every worker runs on its own thread

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "core/spin.h"
#include "matching/events.h"
#include "pipeline/message.h"

namespace Nexus::pipeline{

    // Engine is a MatchingEngine, InboundQueue an SPSCQueue<InboundMessage, N> and OutboundQueue an SPSCQueue<OutboundMessage, N>
    template <typename Engine, typename InboundQueue, typename OutboundQueue>
    class Worker {
        public:
        // The worker owns none of these. While it runs, no other thread may use the engine, which is why the engine needs no locks
        // The symbols must be prepared before run(), because that allocates memory
        Worker(Engine &engine, InboundQueue &inbound, OutboundQueue &outbound) noexcept
        : engine_(engine), inbound_(inbound), outbound_(outbound) {}

        // Returns once the stop message arrives. It is behind the last order in the queue, so every order has been handled by then
        void run() noexcept {
            InboundMessage message;
            while (true){
                while (!inbound_.pop(message)){ // if theres nothing in queue keep thread spinning
                    core::spin_pause();
                }
                if (message.stop) { break; } // last message -> worker stops running
                send_events(message, engine_.process_order(message.order));
            }
            push({.kind = OutboundKind::WORKER_FINISHED}); // last order
        }

        // How many messages found the outbound queue full. A high number means the aggregator can't keep up
        // Not atomic, so only read it after the worker's thread has been joined, or while the whole pipeline is empty
        [[nodiscard]] std::uint64_t full_queue_waits() const noexcept { return full_queue_waits_; }

        private:

        void send_events(const InboundMessage &message, std::span<const matching::Event> events) noexcept {
            // these fields are the same for every event of this order
            OutboundMessage out{
                .symbol = message.order.symbol,
                .message_number = message.message_number,
                .due_time = message.due_time,
                .kind = OutboundKind::NO_EVENTS,
            };
            if (events.empty()){
                push(out); // the aggregator still has to hear that this order is done
                return;
            }
            for (std::size_t i = 0; i < events.size(); ++i){
                out.event = events[i];
                out.kind = i + 1 == events.size() ? OutboundKind::LAST_EVENT : OutboundKind::EVENT; // tags for last event
                push(out);
            }
        }

        // if queue is full, waits -> does not drop any order
        void push(const OutboundMessage &message) noexcept {
            if (outbound_.push(message)) [[likely]] { return; }
            ++full_queue_waits_; // records it down
            while (!outbound_.push(message)){
                core::spin_pause();
            }
        }

        Engine &engine_;
        InboundQueue &inbound_;
        OutboundQueue &outbound_;
        std::uint64_t full_queue_waits_{0};
    };
}
