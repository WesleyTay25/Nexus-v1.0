// First stage: numbers every order and passes it to the worker that owns its symbol. Runs on one thread

#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <utility>

#include "core/spin.h"
#include "core/types.h"
#include "pipeline/message.h"
#include "pipeline/symbol_router.h"
#include "pipeline/worker_queues.h"

namespace Nexus::pipeline{

    // Queue is an SPSCQueue<InboundMessage, N>. It is a template parameter so the tests can use very small queues
    template <typename Queue>
    class Dispatcher {
        public:
        // queues[i] leads to worker i. The dispatcher doesn't own them, and must be the only one pushing into them
        Dispatcher(SymbolRouter router, const WorkerQueues<Queue> &queues) noexcept
        : router_(std::move(router)), queues_(queues){
            assert(queues_.size() == router_.worker_count());
        }

        // due_time is when the order should have been sent, not when we got around to it
        // If we fall behind, the time an order spent waiting for us then counts as latency too
        void dispatch(const matching::InboundOrder &order, core::TimeStamp due_time) noexcept {
            push(queues_[router_.worker_of(order.symbol)], {
                .order = order,
                .message_number = ++message_number_,
                .due_time = due_time,
            });
        }

        // Call once, after the last order. The stop message queues up behind the orders, so every order is still handled
        void stop() noexcept {
            for (Queue *queue : queues_){
                push(*queue, {.stop = true});
            }
        }

        // How many messages found their queue full. A high number means the workers (or the aggregator behind them) can't keep up
        [[nodiscard]] std::uint64_t full_queue_waits() const noexcept { return full_queue_waits_; }

        private:
        // never drops a message: if the queue is full, wait until the worker has made room
        void push(Queue &queue, const InboundMessage &message) noexcept {
            if (queue.push(message)) [[likely]] { return; }
            ++full_queue_waits_;
            while (!queue.push(message)){
                core::spin_pause(); // keeps itself spinning instead of sleeping (sleep -> alert takes around 10 microseconds)
            }
        }

        SymbolRouter router_;
        WorkerQueues<Queue> queues_; // one workerqueue list, with one queue per worker
        MessageNumber message_number_{0};
        std::uint64_t full_queue_waits_{0}; 
    };
}
