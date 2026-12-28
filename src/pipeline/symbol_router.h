// Decides which worker a symbol belongs to. Fixed at startup: a book lives inside one worker, so its symbol can never move

#pragma once

#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include <unordered_map>

#include "core/types.h"

namespace Nexus::pipeline{

    class SymbolRouter {
        public:
        // Deals the symbols out like cards: the first to worker 0, the second to worker 1, and so on
        // Hashing the symbol to pick a worker would be shorter, but with a handful of symbols one worker could easily end up with most of them
        SymbolRouter(std::span<const core::Symbol> symbols, std::size_t worker_count)
        : worker_count_(worker_count){
            assert(worker_count > 0);
            for (const core::Symbol &symbol : symbols){
                workers_.try_emplace(key(symbol), workers_.size() % worker_count); // a symbol listed twice keeps its first worker
            }
        }

        // An unknown symbol goes to worker 0. No engine has a book for it, so worker 0 rejects it and the sender still gets an answer
        [[nodiscard]] std::size_t worker_of(const core::Symbol &symbol) const noexcept {
            const auto it = workers_.find(key(symbol));
            return it == workers_.end() ? 0 : it->second;
        }

        [[nodiscard]] std::size_t worker_count() const noexcept { return worker_count_; }

        private:
        // a symbol is 8 characters, so we can read it as one 64 bit number. That is quicker to hash and compare than text
        [[nodiscard]] static std::uint64_t key(const core::Symbol &symbol) noexcept { return std::bit_cast<std::uint64_t>(symbol); }

        std::unordered_map<std::uint64_t, std::size_t> workers_; // filled once at startup and never changed, so looking up a symbol allocates nothing
        std::size_t worker_count_;
    };
}
