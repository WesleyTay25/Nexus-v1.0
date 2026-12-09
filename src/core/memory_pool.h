// Zero allocation infrastructure for high performance trading systems
// pre-allocate memory in the heap and reuse it, instead of allocating and deallocating memory in the heap on the hot path
// Memory pool is a fixed size block of memory that can be used to allocate and deallocate
// We do not add locks --> memory pool is not thread safe, when dealing with multiple threads, each thread is given its own memory pool

#pragma once

#include <array>
#include <cstddef> // size_t 
#include <memory>

// Condition: 1. O(1) Allocation 2. O(1) Deallocation 3. No call to malloc or free (no new keyword) 4. Cache aligned returns
namespace Nexus::core{

    // we declare N as a template paramter instead of in the constructor because we want the compiler to know N in compile time
    // If the compiler knows N in compile time, it can optimize the code better and inline the functions, such as bitwise operations instead of modulo operations.
    // It can also deal with for loops in parallel instead of sequentially, and unroll the loops to reduce the number of iterations and increase performance.
    // General rule: make as much as possible known in compile time
    template <typename T, std::size_t N>

    class MemoryPool {
        static_assert(N > 0, "MemoryPool size must be greater than 0");
        static_assert(sizeof(T) >= sizeof(void*), "MemoryPool element size must be greater than or equal to pointer size for intrusive free list");

        // we align the struct to 128 bytes because cache line size is 128 bytes, so we want to avoid false sharing and cache line contention
        // we align the struct to the max of 128 bytes and the alignment of T because if T is larger than 128 bytes, we want to align the struct to the alignment of T
        // Mac Os has a cache line of 128 bytes, if hardware has cache line of 64 bytes then we change alignment to 64
        // If we overalign, we waste memory but we avoid facing false sharing
        struct alignas((alignof(T) > 128U) ? alignof(T) : 128U) Slot{
            std::array<std::byte, sizeof(T)> storage{};
        };

        struct FreeNode{
            FreeNode* next;
        };

        public:
        MemoryPool() : slots_(std::make_unique<Slot[]>(N)) {initialise_free_list();}

        // prevent copy or moving semantics because we don't want to have multiple memory pools managing the same memory
        MemoryPool(const MemoryPool&) = delete;
        MemoryPool& operator=(const MemoryPool&) = delete;
        MemoryPool(MemoryPool&&) = delete;
        MemoryPool& operator=(MemoryPool&&) = delete;

        T *allocate() noexcept {
            if(free_list_head_ == nullptr) [[unlikely]]{ // unlikely --> assembly code does predict branch not taken to save cycles + instruction cache optimisation
                return nullptr; // no more free slots
            }
            auto* node = free_list_head_;
            free_list_head_ = free_list_head_->next;
            ++allocated_count;
            return reinterpret_cast<T*>(node);
        };

        void deallocate(T* object) noexcept {
            if(object == nullptr) [[unlikely]]{ 
                return; 
            }
            std::destroy_at(object); // does nothing as T is usually going to be trivially destructible, just to be safe
            auto* node = reinterpret_cast<FreeNode*>(object);
            node->next = free_list_head_;
            free_list_head_ = node;
            --allocated_count;
            return;
        };

        private:
        void initialise_free_list() noexcept {
            free_list_head_ = nullptr;
            for(std::size_t i = 0; i < N; ++i){
                auto* node = reinterpret_cast<FreeNode*>(slots_[i].storage.data()); // .data() returns pointer to storage array
                node->next = free_list_head_;
                free_list_head_ = node;
            }
        }

        std::unique_ptr<Slot[]> slots_; // unique_ptr is a smart pointer / pointer that follows RAII
        FreeNode* free_list_head_{nullptr}; // pointer to the head of the free list
        std::size_t allocated_count{0}; // number of allocated slots
    };

};