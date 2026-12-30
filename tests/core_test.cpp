#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <memory_resource>
#include <set>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/memory_pool.h"
#include "core/recycling_buffer.h"
#include "core/spsc_queue.h"
#include "matching/order.h"
#include "matching/order_book.h"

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

    // is this address a multiple of alignment?
    bool is_aligned(const void *address, std::size_t alignment) {
        return reinterpret_cast<std::uintptr_t>(address) % alignment == 0;
    }

    // Takes every slot of a pool and returns the addresses from low to high
    template <typename Pool>
    std::vector<std::uintptr_t> sorted_slots(Pool &pool) {
        std::vector<std::uintptr_t> addresses;
        while (const void *slot = pool.allocate()) { addresses.push_back(reinterpret_cast<std::uintptr_t>(slot)); }
        std::sort(addresses.begin(), addresses.end());
        return addresses;
    }

    // Experiment 3. A packed pool puts orders exactly 96 bytes apart, without gaps and without overlap
    TEST(MemoryPoolTest, PackedOrdersHaveNoGaps) {
        using Pool = core::MemoryPool<matching::Order, 64, alignof(matching::Order)>;
        static_assert(Pool::slot_size() == 96);
        Pool pool;
        const auto slots = sorted_slots(pool);
        ASSERT_EQ(slots.size(), 64U);
        for (std::size_t i = 1; i < slots.size(); ++i) { ASSERT_EQ(slots[i] - slots[i - 1], 96U); }
    }

    // Without the extra argument, a pool still gives every object its own cache line. The price levels use this
    TEST(MemoryPoolTest, SlotsStartOnACacheLineByDefault) {
        using Pool = core::MemoryPool<matching::Level, 64>;
        static_assert(Pool::slot_size() == 128);
        Pool pool;
        const auto slots = sorted_slots(pool);
        ASSERT_EQ(slots.size(), 64U);
        for (const std::uintptr_t slot : slots) { ASSERT_EQ(slot % 128, 0U); }
    }

    // Neighbours in a packed pool share a cache line, so check that using one order never changes another
    // Fills every slot, frees and refills every second one, and then checks all of them
    TEST(MemoryPoolTest, PackedOrdersDontOverwriteEachOther) {
        core::MemoryPool<matching::Order, 64, alignof(matching::Order)> pool;
        std::vector<matching::Order *> orders;
        const auto create = [&pool](core::OrderId id) {
            matching::Order *order = std::construct_at(pool.allocate());
            order->id = id; // the first field
            order->parent_level = reinterpret_cast<matching::Level *>(id * 64); // the last field, only compared and never followed
            return order;
        };
        for (core::OrderId id = 0; id < 64; ++id) { orders.push_back(create(id)); }
        for (std::size_t i = 0; i < 64; i += 2) { pool.deallocate(orders[i]); }
        for (std::size_t i = 0; i < 64; i += 2) { orders[i] = create(100 + i); }
        for (std::size_t i = 0; i < 64; ++i) {
            const core::OrderId expected = i % 2 == 0 ? 100 + i : i;
            EXPECT_EQ(orders[i]->id, expected);
            EXPECT_EQ(orders[i]->parent_level, reinterpret_cast<matching::Level *>(expected * 64));
        }
    }

    // Guards fix 1.6. A freed node is the next one handed out, a different size never is
    TEST(RecyclingBufferTest, ReusesFreedNodesOfTheSameSize) {
        core::RecyclingBuffer buffer(1024);
        void *first = buffer.allocate(48, 8);
        void *second = buffer.allocate(48, 8);
        EXPECT_NE(first, second);
        buffer.deallocate(first, 48, 8);
        EXPECT_NE(buffer.allocate(40, 8), first);
        EXPECT_EQ(buffer.allocate(48, 8), first);
    }

    // Guards fix 1.6. Same size, stricter alignment: a freed node that only promised 8 byte alignment must not be given to a 64 byte aligned request
    TEST(RecyclingBufferTest, NeverReusesANodeWithADifferentAlignment) {
        core::RecyclingBuffer buffer(1024);
        void *loose = buffer.allocate(64, 8);
        buffer.deallocate(loose, 64, 8);
        void *strict = buffer.allocate(64, 64);
        EXPECT_NE(strict, loose);
        EXPECT_TRUE(is_aligned(strict, 64));
        EXPECT_EQ(buffer.allocate(64, 8), loose) << "a matching request still gets it";
    }

    // Writes down the size and alignment of everything a container asks for, then passes the request on to the heap
    class RecordingResource final : public std::pmr::memory_resource {
        public:
        std::set<std::pair<std::size_t, std::size_t>> requests;

        private:
        void *do_allocate(std::size_t bytes, std::size_t alignment) override {
            requests.emplace(bytes, alignment);
            return std::pmr::new_delete_resource()->allocate(bytes, alignment);
        }
        void do_deallocate(void *address, std::size_t bytes, std::size_t alignment) override {
            std::pmr::new_delete_resource()->deallocate(address, bytes, alignment);
        }
        [[nodiscard]] bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override { return this == &other; }
    };

    // Guards fix 1.6. RecyclingBuffer relies on each container having one node size that never changes. This checks the same container types the order book uses
    // Filled and emptied 3 times with 10'000 entries: the trees must only ever ask for one size, the hash map for one node size plus one bucket array
    TEST(RecyclingBufferTest, EachContainerHasOneNodeSize) {
        constexpr std::int64_t N = 10'000;
        RecordingResource level_requests, stop_requests, order_requests;
        std::pmr::map<core::Price, matching::Level *> levels(&level_requests);
        std::pmr::multimap<core::Price, matching::Order *> stops(&stop_requests);
        std::pmr::unordered_map<core::OrderId, matching::OrderRecord> orders(&order_requests);
        orders.reserve(N);
        for (std::int64_t round = 0; round < 3; ++round) {
            for (std::int64_t i = 0; i < N; ++i) {
                levels.emplace(i, nullptr);
                stops.emplace(i % 100, nullptr);
                orders.insert_or_assign(static_cast<core::OrderId>(round * N + i), matching::OrderRecord{});
            }
            levels.clear();
            stops.clear();
            orders.clear();
        }
        EXPECT_EQ(level_requests.requests.size(), 1U);
        EXPECT_EQ(stop_requests.requests.size(), 1U);
        ASSERT_EQ(order_requests.requests.size(), 2U);
        EXPECT_LE(level_requests.requests.begin()->first, 64U);
        EXPECT_LE(stop_requests.requests.begin()->first, 64U);
        EXPECT_LE(order_requests.requests.begin()->first, 64U) << "the node";
        EXPECT_GT(order_requests.requests.rbegin()->first, 64U) << "the bucket array";
    }

    // Guards fix 1.6. Fills and empties a map and a hash map 5 times, from buffers with room for only one round. It aborts if freed nodes are not reused
    TEST(RecyclingBufferTest, MapsCanBeRefilledForever) {
        constexpr std::uint64_t N = 10'000;
        core::RecyclingBuffer tree_buffer(N * 64U); // more than one round needs, less than two
        core::RecyclingBuffer hash_buffer(N * 80U); // 16 extra bytes per entry for the bucket array
        std::pmr::map<std::uint64_t, std::uint64_t> tree(&tree_buffer);
        std::pmr::unordered_map<std::uint64_t, std::uint64_t> hash(&hash_buffer);
        hash.reserve(N);
        for (std::uint64_t round = 0; round < 5; ++round) {
            for (std::uint64_t i = 0; i < N; ++i) {
                tree.emplace(round * N + i, i);
                hash.emplace(round * N + i, i);
            }
            EXPECT_EQ(tree.size(), N);
            EXPECT_EQ(hash.size(), N);
            tree.clear();
            hash.clear();
        }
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

    // One thread: the producer still thinks the queue is full after the consumer has made room, because its copy of head is old
    // It must look at the real head before giving up. Goes around the ring many times, with a different number of free slots every time
    TEST(SpscQueueTest, FullQueueAcceptsAgainAfterEveryPop) {
        core::SPSCQueue<int, 4> queue;
        int pushed = 0;
        int popped = 0;
        int value = -1;
        while (queue.push(pushed)) { ++pushed; }
        ASSERT_EQ(pushed, 4);
        for (int round = 0; round < 1'000; ++round) {
            const int free_slots = round % 4 + 1;
            for (int i = 0; i < free_slots; ++i) {
                ASSERT_TRUE(queue.pop(value));
                ASSERT_EQ(value, popped++);
            }
            for (int i = 0; i < free_slots; ++i) { ASSERT_TRUE(queue.push(pushed++)); }
            ASSERT_FALSE(queue.push(-1)) << "there were only " << free_slots << " free slots";
            ASSERT_EQ(queue.size(), 4U);
        }
    }

    // One thread: the consumer has seen an empty queue, so its copy of tail is old. It must notice every new item right away,
    // receive exactly as many as were pushed, and then see an empty queue again
    TEST(SpscQueueTest, EmptyQueueSeesEveryNewItem) {
        core::SPSCQueue<int, 4> queue;
        int pushed = 0;
        int popped = 0;
        int value = -1;
        ASSERT_FALSE(queue.pop(value));
        for (int round = 0; round < 1'000; ++round) {
            const int items = round % 4 + 1;
            for (int i = 0; i < items; ++i) { ASSERT_TRUE(queue.push(pushed++)); }
            for (int i = 0; i < items; ++i) {
                ASSERT_TRUE(queue.pop(value));
                ASSERT_EQ(value, popped++);
            }
            ASSERT_FALSE(queue.pop(value));
            ASSERT_TRUE(queue.empty());
        }
    }

    // Two threads: one pushes 0 to 499'999, the other must receive every number in order
    // Run it under ThreadSanitizer too (cmake --preset tsan), which reports data races that happen to give the right answer
    template <std::size_t Capacity>
    void expect_order_kept_across_threads() {
        constexpr std::uint64_t N = 500'000;
        auto queue = std::make_unique<core::SPSCQueue<std::uint64_t, Capacity>>();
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

    TEST(SpscQueueTest, KeepsOrderAcrossThreads) { expect_order_kept_across_threads<1'024>(); }

    // With only 2 slots the queue is full or empty almost all the time, so both sides keep having to refresh their copy
    TEST(SpscQueueTest, KeepsOrderAcrossThreadsWithATinyQueue) { expect_order_kept_across_threads<2>(); }

} // namespace
