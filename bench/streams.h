// Inputs for the pipeline benchmark: the `market` scenario for several symbols at once, mixed into one stream of orders

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "bench/scenarios.h"
#include "bench/workload.h"
#include "pipeline/symbol_router.h"
#include "support/rng.h"

namespace Nexus::bench{

    // what the reference book says about one symbol
    struct Expected{
        std::uint64_t digest{0}; // of all its events, setup included
        std::size_t setup_events{0};
        std::size_t timed_events{0};
    };

    struct Stream{
        std::string name;
        std::string description;
        std::vector<core::Symbol> symbols;
        std::vector<Expected> expected; // one per symbol
        std::vector<InboundOrder> setup; // fills the books, never timed
        std::vector<InboundOrder> messages; // the part we measure
        std::uint64_t hash{0}; // two results may only be compared if this is equal

        [[nodiscard]] std::size_t setup_events() const { return sum(&Expected::setup_events); }
        [[nodiscard]] std::size_t timed_events() const { return sum(&Expected::timed_events); }

        private:
        [[nodiscard]] std::size_t sum(std::size_t Expected::*field) const {
            std::size_t total = 0;
            for (const Expected &one : expected) { total += one.*field; }
            return total;
        }
    };

    // Shuffles several lists into one. Every list keeps its own order, because an order must arrive before its cancel
    // Picking a list with a chance equal to what it still has left spreads all of them evenly from start to end
    [[nodiscard]] inline std::vector<InboundOrder> interleave(const std::vector<const std::vector<InboundOrder> *> &lists, support::Rng &rng){
        std::size_t left = 0;
        for (const auto *list : lists) { left += list->size(); }
        std::vector<InboundOrder> mixed;
        mixed.reserve(left);
        std::vector<std::size_t> next(lists.size(), 0);
        for (; left > 0; --left){
            std::uint64_t pick = rng.below(left);
            std::size_t list = 0;
            while (pick >= lists[list]->size() - next[list]){
                pick -= lists[list]->size() - next[list];
                ++list;
            }
            mixed.push_back((*lists[list])[next[list]++]);
        }
        return mixed;
    }

    // messages_per_symbol: how busy each symbol is. Every symbol starts with `live` resting orders and `parked` stops, whatever its share
    [[nodiscard]] inline Stream make_stream(std::string name, std::string description, const std::vector<std::size_t> &messages_per_symbol,
        std::size_t live = 10'000, std::size_t parked = 500){
        Stream stream{.name = std::move(name), .description = std::move(description), .symbols = {}, .expected = {}, .setup = {}, .messages = {}};
        std::vector<Workload> workloads;
        for (std::size_t i = 0; i < messages_per_symbol.size(); ++i){
            const core::Symbol symbol = core::make_symbol("SYM" + std::to_string(i));
            workloads.push_back(make_market(live, parked, messages_per_symbol[i], symbol, i + 1));
            const Workload &workload = workloads.back();
            stream.symbols.push_back(symbol);
            stream.expected.push_back({workload.expected_digest, workload.setup_events, workload.timed_events});
            stream.hash = (stream.hash ^ workload.hash) * 0x9E3779B97F4A7C15ULL;
        }
        std::vector<const std::vector<InboundOrder> *> setups;
        std::vector<const std::vector<InboundOrder> *> messages;
        for (const Workload &workload : workloads){
            setups.push_back(&workload.setup);
            messages.push_back(&workload.messages);
        }
        support::Rng rng(1);
        stream.setup = interleave(setups, rng);
        stream.messages = interleave(messages, rng);
        return stream;
    }

    // Only the orders that one worker would get. Shows how fast an engine is when it has fewer books to look after
    [[nodiscard]] inline Stream share_of_worker(const Stream &all, std::size_t worker, std::size_t worker_count){
        const pipeline::SymbolRouter router(all.symbols, worker_count);
        Stream share{.name = all.name + "-share", .description = "", .symbols = {}, .expected = {}, .setup = {}, .messages = {}};
        share.hash = (all.hash ^ (worker_count * 100 + worker + 1)) * 0x9E3779B97F4A7C15ULL; // fewer orders, so it must not look like the same input
        for (std::size_t i = 0; i < all.symbols.size(); ++i){
            if (router.worker_of(all.symbols[i]) != worker) { continue; }
            share.symbols.push_back(all.symbols[i]);
            share.expected.push_back(all.expected[i]);
        }
        for (const InboundOrder &order : all.setup) { if (router.worker_of(order.symbol) == worker) { share.setup.push_back(order); } }
        for (const InboundOrder &order : all.messages) { if (router.worker_of(order.symbol) == worker) { share.messages.push_back(order); } }
        return share;
    }

    // ------------------ THE THREE INPUTS ------------------------------

    inline constexpr std::size_t STREAM_MESSAGES = 1'000'000;

    // the best case: 8 symbols that are all equally busy, so every worker gets the same amount of work
    [[nodiscard]] inline Stream make_balanced(){
        return make_stream("balanced", "8 symbols, all equally busy", std::vector<std::size_t>(8, STREAM_MESSAGES / 8));
    }

    // closer to a real market: one symbol gets half of all orders. A symbol can't be split, so its worker has more to do than the others
    [[nodiscard]] inline Stream make_hot(){
        std::vector<std::size_t> messages(8, STREAM_MESSAGES / 14);
        messages[0] = STREAM_MESSAGES / 2;
        return make_stream("hot", "8 symbols, one gets half of all orders", messages);
    }

    // the worst case: a single symbol always stays on one worker, so more workers can't help
    [[nodiscard]] inline Stream make_single(){
        return make_stream("single", "1 symbol, so extra workers can't help", {STREAM_MESSAGES});
    }
}
