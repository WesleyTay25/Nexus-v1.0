// Memory for our node based containers (map, multimap, unordered_map)
// One big block is allocated at startup. New nodes are cut from it by moving a cursor forward, and freed nodes go on a free list to be used again
// Same idea as MemoryPool, but a container picks its own node size, so we only learn the size and alignment when it frees its first node
// They never change after that: a container has one node type, so sizeof and alignof are fixed at compile time
// Nodes are packed at their exact size, because rounding them up to 64 bytes means fewer fit in the cache (about 50% slower with 300k live orders)
// Like MemoryPool it is not thread safe, and each container needs its own buffer because one free list only holds one kind of node

// ------ NOTE ---------
// unordered maps have a bucket array each pointing to their own linked list (nodes)
// so we include a bump allocator to accomodate to varying memory size requiremnts
// 1. bump allocator gives the chunk of memory to unorderedmap for bucket array
// 2. afterwards, every node it needs it will cut and allocate as per normal
// its only becasue of the bucket array that we cannot pre slice the memory pool just like what we did for memory_pool.h

#pragma once

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <memory_resource>

#include "core/memory_pool.h" // for the ASAN_POISON macros

namespace Nexus::core{

    // inherit from std::pmr::memory_resource
    class RecyclingBuffer final : public std::pmr::memory_resource {
        public:
        explicit RecyclingBuffer(std::size_t bytes)
        : storage_(std::make_unique<std::byte[]>(bytes)),
        cursor_(storage_.get()),
        remaining_(bytes) {}

        // containers keep a pointer to their buffer, so it must never move
        RecyclingBuffer(const RecyclingBuffer &) = delete;
        RecyclingBuffer &operator=(const RecyclingBuffer &) = delete;
        RecyclingBuffer(RecyclingBuffer &&) = delete;
        RecyclingBuffer &operator=(RecyclingBuffer &&) = delete;

        ~RecyclingBuffer() override { ASAN_UNPOISON_MEMORY_REGION(storage_.get(), static_cast<std::size_t>(cursor_ - storage_.get())); } // hand the memory back unmarked

        private:
        struct FreeNode {
            FreeNode *next;
        };

        // map nodes are approximately 40 to 48 bytes here. 
        // Anything bigger than this is a hash table's bucket array, not a node (this is an assumption -> array may take less than 64 bytes -> but isok we can handle that :)
        // We handle it by calling reserve() before the first insert: the array then never grows, and never lands on the free list
        static constexpr std::size_t MAX_NODE_BYTES = 64U;

        // checks if requested size and alignment match the nodes we hand out
        // same size is not enough, a node with a stricter alignment may not be allowed to start at this address
        [[nodiscard]] bool matches_node(std::size_t bytes, std::size_t alignment) const noexcept {
            return bytes == node_bytes_ && alignment == node_alignment_;
        }

        void *do_allocate(std::size_t bytes, std::size_t alignment) override {
            // all nodes requested will go here once there are freed ones to reuse
            if (free_list_head_ != nullptr && matches_node(bytes, alignment)) { // reuse the most recently freed node
                FreeNode *node = free_list_head_;
                ASAN_UNPOISON_MEMORY_REGION(node, bytes); // must come before we read node->next
                free_list_head_ = node->next;
                return node;
            }

            // nothing to reuse, means that this is the bucket array or a brand new node so bump allocator handles that
            void *address = cursor_;
            if (std::align(alignment, bytes, address, remaining_) == nullptr) [[unlikely]] { // moves address up to the alignment, nullptr if it doesn't fit
                std::fputs("RecyclingBuffer: out of memory\n", stderr);
                std::abort(); // never fall back to the heap, fail loudly instead
            }
            cursor_ = static_cast<std::byte *>(address) + bytes;
            remaining_ -= bytes;
            return address;
        }

        void do_deallocate(void *address, std::size_t bytes, std::size_t alignment) override {
            if (node_bytes_ == 0 && bytes <= MAX_NODE_BYTES && bytes >= sizeof(FreeNode) && alignment >= alignof(FreeNode)) {
                node_bytes_ = bytes; // first node freed, from now on we know what a node looks like
                node_alignment_ = alignment;
            }
            if (!matches_node(bytes, alignment)) {
                return; // an old bucket array: not reusable as a node, so it stays used up until the buffer is destroyed
            }
            auto *node = static_cast<FreeNode *>(address);
            node->next = free_list_head_;
            free_list_head_ = node;
            ASAN_POISON_MEMORY_REGION(node, bytes); // from here on, touching this node is a bug
        }

        // memory from one buffer can only be freed by the same buffer
        [[nodiscard]] bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override { return this == &other; }

        std::unique_ptr<std::byte[]> storage_;
        std::byte *cursor_; // start of the part that was never used
        std::size_t remaining_; // bytes left after the cursor
        FreeNode *free_list_head_{nullptr};
        std::size_t node_bytes_{0}; // 0 until the first node is freed
        std::size_t node_alignment_{0};
    };

}
