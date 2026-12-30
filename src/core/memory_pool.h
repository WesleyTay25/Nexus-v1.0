// Zero allocation infrastructure for high performance trading systems
// pre-allocate memory in the heap and reuse it, instead of allocating and deallocating memory in the heap on the hot path
// Memory pool is a fixed size block of memory that can be used to allocate and deallocate
// We do not add locks --> memory pool is not thread safe, when dealing with multiple threads, each thread is given its own memory pool

#pragma once

#include <array>
#include <cstddef> // size_t 
#include <memory>

// AddressSanitizer only watches the heap, and the pool never gives its memory back to the heap, so it cannot see a read of a freed slot
// In sanitizer builds we mark (poison) freed slots ourselves, so touching one is reported. In normal builds these macros do nothing
#if defined(__SANITIZE_ADDRESS__) // GCC
#define NEXUS_ASAN 1
#elif defined(__has_feature) // Clang
#if __has_feature(address_sanitizer)
#define NEXUS_ASAN 1
#endif
#endif
#ifdef NEXUS_ASAN
#include <sanitizer/asan_interface.h>
#else
#define ASAN_POISON_MEMORY_REGION(address, size) ((void)0)
#define ASAN_UNPOISON_MEMORY_REGION(address, size) ((void)0)
#endif

// Condition: 1. O(1) Allocation 2. O(1) Deallocation 3. No call to malloc or free (no new keyword) 4. Cache aligned returns
namespace Nexus::core{

    // we declare N as a template paramter instead of in the constructor because we want the compiler to know N in compile time
    // If the compiler knows N in compile time, it can optimize the code better and inline the functions, such as bitwise operations instead of modulo operations.
    // It can also deal with for loops in parallel instead of sequentially, and unroll the loops to reduce the number of iterations and increase performance.
    // General rule: make as much as possible known in compile time
    // SlotAlignment: every slot starts at a multiple of this. 128 gives each object its own cache line, alignof(T) packs them as closely as possible
    template <typename T, std::size_t N, std::size_t SlotAlignment = 128U>

    class MemoryPool {
        static_assert(N > 0, "MemoryPool size must be greater than 0");
        static_assert(sizeof(T) >= sizeof(void*), "MemoryPool element size must be greater than or equal to pointer size for intrusive free list");

        // By default every slot starts at the beginning of a cache line (128 bytes on Apple Silicon, 64 bytes on x86 -> change to 64 there)
        // Main purpose: prevent line straddling (an object starting in one cache line and ending in the next)
        // we must never give T less alignment than it requires, otherwise placing a T in the slot is undefined behaviour
        struct alignas((alignof(T) > SlotAlignment) ? alignof(T) : SlotAlignment) Slot{
            std::array<std::byte, sizeof(T)> storage{};
        };

        static_assert(alignof(Slot) >= alignof(void*), "a free slot stores a pointer, so it must be aligned for one");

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

        ~MemoryPool() { ASAN_UNPOISON_MEMORY_REGION(slots_.get(), N * sizeof(Slot)); } // hand the memory back unmarked

        T *allocate() noexcept {
            if(free_list_head_ == nullptr) [[unlikely]]{ // unlikely --> assembly code does predict branch not taken to save cycles + instruction cache optimisation
                return nullptr; // no more free slots
            }
            auto* node = free_list_head_;
            ASAN_UNPOISON_MEMORY_REGION(node, sizeof(Slot)); // must come before we read node->next
            free_list_head_ = node->next;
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
            ASAN_POISON_MEMORY_REGION(node, sizeof(Slot)); // from here on, touching this slot is a bug
            return;
        };

        [[nodiscard]] std::size_t in_use() const noexcept { return allocated_count; }

        // how much memory one object takes up, including unused space
        [[nodiscard]] static constexpr std::size_t slot_size() noexcept { return sizeof(Slot); }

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