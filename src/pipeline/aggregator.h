// Last stage: collects the events of all workers into one stream and gives each one a global sequence number. Runs on one thread

#pragma once

#include <cstddef>

#include "core/spin.h"
#include "core/types.h"
#include "pipeline/message.h"
#include "pipeline/worker_queues.h"

namespace Nexus::pipeline{

    // Queue is an SPSCQueue<OutboundMessage, N>
    // The benchmark reads the clock in order_done: latency = now - due_time. Without a benchmark nobody pays for reading the clock
    template <typename Queue, typename Output>
    class Aggregator {
        public:
        // queues[i] comes from worker i. The aggregator doesn't own them, and must be the only one popping from them
        Aggregator(const WorkerQueues<Queue> &queues, Output &output) noexcept
        : queues_(queues), output_(output) {}

        // Returns once every worker has finished and everything they sent has been handled
        void run() noexcept {
            std::size_t running = queues_.size(); // keeps track of number of workers running
            while (running > 0){
                bool idle = true;
                // visit the workers in turn and take one order from each, so a busy worker can't make the others wait forever
                for (Queue *queue : queues_){
                    OutboundMessage message;
                    if (!queue->pop(message)) { continue; }
                    idle = false;
                    if (message.kind == OutboundKind::WORKER_FINISHED){ // worker is finishd
                        --running; // its queue stays empty from now on
                        continue;
                    }
                    take_order(*queue, message);
                }
                if (idle) { core::spin_pause(); } // keeps thread running
            }
        }

        // the last global sequence number handed out, so also the number of events so far
        [[nodiscard]] core::SequenceNumber last_global_sequence() const noexcept { return global_sequence_; }

        private:
        // Handles one order completely. The events of an order stay together in the global stream, even if we have to wait a moment for the rest
        // That can't block forever: the worker has already matched the order and only has to finish copying its events
        void take_order(Queue &queue, OutboundMessage &message) noexcept {
            while (true){
                if (message.kind != OutboundKind::NO_EVENTS){ // either last event or event just output event and increment sequence
                    output_.event(message, ++global_sequence_);  // TODO:
                }
                if (message.kind != OutboundKind::EVENT){ // last_event or no_events -> order is done
                    output_.order_done(message); // TODO:
                    return;
                }
                while (!queue.pop(message)){
                    core::spin_pause();
                }
            }
        }

        WorkerQueues<Queue> queues_; // outbound SPSC queues
        Output &output_;
        core::SequenceNumber global_sequence_{0};
    };
}
