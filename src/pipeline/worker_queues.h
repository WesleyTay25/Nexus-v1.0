// A short list with one queue per worker. Used by the dispatcher (queues to the workers) and the aggregator (queues from the workers)
// queue -> worker (worker contains multiple orderbooks)

#pragma once

#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

namespace Nexus::pipeline{

    inline constexpr std::size_t MAX_WORKERS = 16; // every worker needs its own fast core, so this is more than enough

    // Works like a std::vector of pointers, but the pointers live inside the object, so it never touches the heap
    // It doesn't own the queues, they must outlive it
    template <typename Queue>
    class WorkerQueues {
        public:
        WorkerQueues() = default;
        WorkerQueues(std::initializer_list<Queue *> queues) noexcept {
            for (Queue *queue : queues) { add(*queue); }
        }

        // the first queue added belongs to worker 0, the next one to worker 1, and so on
        void add(Queue &queue) noexcept {
            if (count_ == MAX_WORKERS) [[unlikely]] {
                std::fputs("WorkerQueues: too many workers\n", stderr);
                std::abort(); // only possible at startup
            }
            queues_[count_++] = &queue;
        }

        [[nodiscard]] Queue &operator[](std::size_t worker) const noexcept { return *queues_[worker]; }
        [[nodiscard]] std::size_t size() const noexcept { return count_; }

        // lets us write: for (Queue *queue : queues)
        [[nodiscard]] Queue *const *begin() const noexcept { return queues_.data(); }
        [[nodiscard]] Queue *const *end() const noexcept { return queues_.data() + count_; }

        private:
        std::array<Queue *, MAX_WORKERS> queues_{};
        std::size_t count_{0};
    };
}
