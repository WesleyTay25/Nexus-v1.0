/* 3 types of thread: 
    1. Pipeline class and dispatcher is under one thread
    2. Each lane has its own thread Inbound queue -> worker (matching engine) -> Outbound queue
    3. Aggregator class
*/



#pragma once

#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <span>
#include <thread>

#include "core/spsc_queue.h"
#include "core/thread_priority.h"
#include "core/types.h"
#include "pipeline/aggregator.h"
#include "pipeline/dispatcher.h"
#include "pipeline/message.h"
#include "pipeline/symbol_router.h"
#include "pipeline/worker.h"
#include "pipeline/worker_queues.h"

namespace Nexus::pipeline{

    template <typename Engine, typename Output, std::size_t InboundCapacity = 1'024, std::size_t OutboundCapacity = 1'024>
    class Pipeline {
        public:
        // Allocates everything and starts the threads, so do this at startup. Nothing is allocated after this
        // The thread that creates the pipeline is the dispatcher: only that thread may call dispatch() and stop()
        Pipeline(std::span<const core::Symbol> symbols, std::size_t worker_count, Output &output)
        : router_(symbols, checked(worker_count)),
          lanes_(make_lanes(symbols, router_)),
          dispatcher_(router_, inbound_queues()),
          aggregator_(outbound_queues(), output){
            aggregator_thread_ = std::thread([this] {
                core::prefer_fast_core(); // tries to pin one thread to one core (macOS doesnt allow that so we do the next best thing)
                aggregator_.run();
            });
            for (std::size_t i = 0; i < worker_count; ++i){ // creates a worker thread for each lane
                lanes_[i]->thread = std::thread([&lane = *lanes_[i]] {
                    core::prefer_fast_core();
                    lane.worker.run();
                });
            }
        }

        ~Pipeline() { stop(); } // deconstructor must stop the thread first

        Pipeline(const Pipeline &) = delete;
        Pipeline &operator=(const Pipeline &) = delete;

        void dispatch(const matching::InboundOrder &order, core::TimeStamp due_time) noexcept {
            assert(!stopped_);
            dispatcher_.dispatch(order, due_time);
        }

        // Returns once every order sent so far has gone all the way through. No orders after this. Calling it twice is fine
        void stop() noexcept {
            if (stopped_) { return; }
            stopped_ = true;
            dispatcher_.stop(); // each worker finishes its orders, tells the aggregator, and returns
            for (std::size_t i = 0; i < router_.worker_count(); ++i) { lanes_[i]->thread.join(); } // ends the worker threads
            aggregator_thread_.join(); // end aggregator thread
        }

        // Results. The threads write these without locks, so only read them after stop()
        // The two wait counters may also be read while the pipeline is empty: every order sent so far has reached order_done(), and the output has told
        // this thread so through an atomic. The workers then have nothing to do, so nobody is writing. The benchmark needs that to leave out its setup
        [[nodiscard]] core::SequenceNumber last_global_sequence() const noexcept { assert(stopped_); return aggregator_.last_global_sequence(); }

        // keeps track on how often a queue was full -> whether dispatcher or aggregator waits
        [[nodiscard]] std::uint64_t dispatcher_waits() const noexcept { return dispatcher_.full_queue_waits(); }
        [[nodiscard]] std::uint64_t worker_waits(std::size_t worker) const noexcept { return lanes_[worker]->worker.full_queue_waits(); }

        private:
        using InboundQueue = core::SPSCQueue<InboundMessage, InboundCapacity>;
        using OutboundQueue = core::SPSCQueue<OutboundMessage, OutboundCapacity>;

        // engine, in and outbound SPSC queues. Lanes are the entire workflow
        struct Lane {
            Engine engine;
            InboundQueue inbound;
            OutboundQueue outbound;
            Worker<Engine, InboundQueue, OutboundQueue> worker{engine, inbound, outbound};
            std::thread thread;
        };
        using Lanes = std::array<std::unique_ptr<Lane>, MAX_WORKERS>; // array of pointers to each lane (full pipeline)

        // checks for valid number of workers
        [[nodiscard]] static std::size_t checked(std::size_t worker_count) noexcept {
            if (worker_count == 0 || worker_count > MAX_WORKERS) {
                std::fputs("Pipeline: the number of workers must be between 1 and 16\n", stderr);
                std::abort();
            }
            return worker_count;
        }

        // asks the same router as the dispatcher, so every order arrives at the worker that has its book
        [[nodiscard]] static Lanes make_lanes(std::span<const core::Symbol> symbols, const SymbolRouter &router) {
            Lanes lanes;
            for (std::size_t i = 0; i < router.worker_count(); ++i) { lanes[i] = std::make_unique<Lane>(); } // creates correct number of lanes for each worker
            for (const core::Symbol &symbol : symbols) { lanes[router.worker_of(symbol)]->engine.prepare_symbol({&symbol, 1}); } // respective engine prepares their order books
            return lanes;
        }

        // keeps track of all the inbound queues working
        [[nodiscard]] WorkerQueues<InboundQueue> inbound_queues() const noexcept {
            WorkerQueues<InboundQueue> queues;
            for (std::size_t i = 0; i < router_.worker_count(); ++i) { queues.add(lanes_[i]->inbound); }
            return queues;
        }

        // keeps track of all the outbound queues working
        [[nodiscard]] WorkerQueues<OutboundQueue> outbound_queues() const noexcept {
            WorkerQueues<OutboundQueue> queues;
            for (std::size_t i = 0; i < router_.worker_count(); ++i) { queues.add(lanes_[i]->outbound); }
            return queues;
        }

        SymbolRouter router_;
        Lanes lanes_;
        // both aggregator and dispatcher threads updates their own counters, we ensure that each they live on separate cache lines to avoid false sharing
        alignas(128) Dispatcher<InboundQueue> dispatcher_;
        alignas(128) Aggregator<OutboundQueue, Output> aggregator_;
        alignas(128) std::thread aggregator_thread_;
        bool stopped_{false};
    };
}
