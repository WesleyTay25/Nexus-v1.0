#include <gtest/gtest.h>

#include <memory>
#include <thread>
#include <vector>

#include "core/memory_pool.h"
#include "core/spsc_queue.h"
#include "matching/order.h"

using namespace Nexus;

namespace {

    // A pool of 4 gives out 4 slots, then nullptr. A freed slot is the next one handed out
    TEST(MemoryPoolTest, HandsOutEverySlotOnceThenNull) {
        core::MemoryPool<matching::Order, 4> pool;
        std::vector<matching::Order *> slots;
        for (int i = 0; i < 4; ++i) {
            slots.push_back(pool.allocate());
        }
        EXPECT_EQ(pool.allocate(), nullptr);
        EXPECT_EQ(pool.in_use(), 4U);
        std::construct_at(slots[2]);
        pool.deallocate(slots[2]);
        EXPECT_EQ(pool.allocate(), slots[2]);
    }

    // One thread: popping an empty queue fails, 4 pushes fit, the 5th fails, and items come out first-in first-out
    TEST(SpscQueueTest, FullAndEmpty) {
        core::SPSCQueue<int, 4> queue;
        int value = 0;
        EXPECT_FALSE(queue.pop(value));
        for (int i = 0; i < 4; ++i) {
            EXPECT_TRUE(queue.push(i));
        }
        EXPECT_FALSE(queue.push(4));
        EXPECT_TRUE(queue.pop(value));
        EXPECT_EQ(value, 0);
    }

    // Two threads: one pushes 0 to 499'999, the other must receive every number in order
    // Run it under ThreadSanitizer too (cmake --preset tsan), which reports data races that happen to give the right answer
    TEST(SpscQueueTest, KeepsOrderAcrossThreads) {
        constexpr std::uint64_t N = 500'000;
        auto queue = std::make_unique<core::SPSCQueue<std::uint64_t, 1024>>();
        std::thread producer([&queue] {
            for (std::uint64_t i = 0; i < N;) {
                if (queue->push(i)) {
                    ++i;
                } else {
                    std::this_thread::yield();
                }
            }
        });
        std::uint64_t value = 0;
        std::uint64_t mistakes = 0;
        for (std::uint64_t i = 0; i < N;) {
            if (queue->pop(value)) {
                mistakes += value != i ? 1U : 0U;
                ++i;
            } else {
                std::this_thread::yield();
            }
        }
        producer.join();
        EXPECT_EQ(mistakes, 0U);
    }

} // namespace
