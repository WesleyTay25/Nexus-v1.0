// To support producer and consumer threads and to avoid lock contention, we use a SPSC queue
// SPSC queue is a queue with a ring buffer to ensure that a slot is only written by the producer and read by the consumer, and a slot is only read by the consumer after it has been written by the producer

#pragma once

#include <array>
#include <atomic>
#include <cstddef> 
#include <cstdint>
#include <type_traits>

namespace Nexus::core{

    template <typename T, std::size_t N> class SPSCQueue {
        static_assert(N > 1, "SPSCQueue size must be greater than 1");
        static_assert((N & (N - 1U)) == 0U, "SPSCQueue size must be a power of 2"); // we use a power of 2 to avoid modulo operations and use bitwise operations
        // The U is a suffix to indicate that the literal is an unsigned integer
        static_assert(std::is_trivially_copyable_v<T>, "SPSCQueue element type must be trivially copyable");

        // We align the cursor to 128 to ensure that each cursor will be in its own cache line to avoid false sharing
        struct alignas(128) Cursor{
            std::atomic<std::uint64_t> value{0}; // ensure operations on cursor are atomic to avoid racing condition

            /* 
                We run into a new issue where two threads are interacting with the same cache line -> True sharing
                this happens where a thread wants to read the cache line and has to fetch it from the other core 
                or when a thread wants to modify it and has to take ownership over the cache line
                both cause a lot of latency problems
                We keep a local copy of the cursor to reduce these event from happening 

                Main idea: the cache_other is our most recent observation of where the queue is at
                In the producer thread (dispatcher) it still tracks how many items are added into the queue but does not know 
                how many are cleared by the consumer (worker)
                It looks at the current info it has and checks if the queue looks full, when it looks full then it fetches the cache line
                to see the real value (like schrodinger's cat lmao)

                ie. last i checked, my queue has 2 customers with capacity of 4. Idc about my queue and just keep track how many more people enter
                if 2 more enter, theres a chance my queue is full. so i go and check it and realise my queue now has 2 customers (becasue the rest were cleared)
            */

            std::uint64_t cached_other{0};
        };

        /*
        There is an issue where the compiler might reorder the instructions in the push and pop functions
        this may cause an issue where the consumer might read a value that producer hasnt written yet leading to undefined behaviour

        To avoid this we use memory order release/acquire
        memory order release/acquire is a pair. basically release is used by producer to let consumer know their "order" is ready  
        acquire is for the consumer to wait until producer has released the order to ensure that the consumer sees the latest value of the order.
        */ 
 
        public:
        bool push(const T &value) noexcept {
            const std::uint64_t tail = tail_.value.load(std::memory_order_relaxed); // compiler is allowed to reorder instructions

            if(tail - tail_.cached_other == N) [[unlikely]]{ // looks full, so get the real head
                tail_.cached_other = head_.value.load(std::memory_order_acquire); // the consumer is done reading every slot before this
                if(tail - tail_.cached_other == N) { // queue is really full
                    return false;
                }
            }
            buffer_[tail & MASK] = value;
            tail_.value.store(tail + 1, std::memory_order_release);
            return true;
        };

        // we return bool instead of optional<T> to avoid the overhead of constructing and destructing an optional object
        bool pop(T &value) noexcept {
            const std::uint64_t head = head_.value.load(std::memory_order_relaxed); // compiler is allowed to reorder instructions

            // Same idea: with an old copy the queue looks emptier than it is, so we can't read a slot that isn't written yet
            if(head_.cached_other == head) [[unlikely]]{ // looks empty, so get the real tail
                head_.cached_other = tail_.value.load(std::memory_order_acquire); // every write to the buffer before this is visible to consumer
                if(head_.cached_other == head) { // queue is really empty
                    return false;
                }
            }
            value = buffer_[head & MASK]; // value is by reference, so we don't need to copy the value
            head_.value.store(head + 1, std::memory_order_release);
            return true;
        };

        // -----------------------------------------------------------------------------------------
        // functions below are optional, but they are useful for debugging and monitoring the queue
        // -----------------------------------------------------------------------------------------

        // [[nodiscard]] is a C++17 attribute that indicates that the return value of a function should not be ignored, and the compiler will generate a warning if the return value is ignored
        // If Head == Tail, this means that consumer has caught up to producer meaning that there is no more data to consume
        [[nodiscard]] bool empty() const noexcept {
            const std::uint64_t head = head_.value.load(std::memory_order_acquire);
            const std::uint64_t tail = tail_.value.load(std::memory_order_acquire);
            return head == tail;
        };

        // If Tail - Head == N, this means that producer has caught up to consumer meaning that there is no more space to produce
        [[nodiscard]] bool full() const noexcept {
            const std::uint64_t head = head_.value.load(std::memory_order_acquire);
            const std::uint64_t tail = tail_.value.load(std::memory_order_acquire);
            return tail - head == N;
        };

        // The difference between tail and head is the number of elements in queue AKA size
        [[nodiscard]] std::size_t size() const noexcept {
            const std::uint64_t head = head_.value.load(std::memory_order_acquire);
            const std::uint64_t tail = tail_.value.load(std::memory_order_acquire);
            return static_cast<std::size_t>(tail - head); 
        };

        private:
        static constexpr std::size_t MASK = N - 1U;
        std::array<T, N> buffer_{};

        Cursor head_{}; // head is only written by the consumer and read by the producer
        Cursor tail_{}; // tail is only written by the producer and read by the consumer
    };
};