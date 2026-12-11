// Specify types for project

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <string_view>
#include <type_traits>

namespace Nexus::core{

    using Price = std::int64_t; // we are not using floating point representation (we just multiply by 10k) -> inaccurate float arithmetic
    using Quantity = std::uint32_t; 
    using OrderId = std::uint64_t; 
    using SequenceNumber = std::uint64_t; // tracks every state changing event
    using TimeStamp = std::uint64_t; 
    using ParticipantId = std::uint32_t; // dont store usernames or any other identifiers
    using MatchId = std::uint64_t; 
    inline constexpr Price PRICE_SCALE = 10'000;

    enum class Side : std::uint8_t{
        BUY,
        SELL,
    };

    enum class OrderType : std::uint8_t{
        LIMIT,
        MARKET,
        IOC, // Immediate or Cancel -> buy x amt of shares right now at at least y price, lets say i hit x/2 shares purchased and the remaining isnt fulfilled, i cancel
        FOK, // Fill or Kill -> like IOC but no partial fills
        GTC, 
        STOP, // if stock drops to a certain value, sell immediately to prevent losses -> trigger price leads to market sell
        STOP_LIMIT, // stock drops to certain value, limit sell -> trigger price leads to limit sell
        ICEBERG, // shows only a portion of how much shares you are willing to buy/sell, remaining order will be inserted to the back of the queue
        POST_ONLY, // refuse to take existing order, only someone takes my offer -> do not incur taker fee
    };

    enum class OrderStatus : std::uint8_t{
        NEW,
        ACCEPTED,
        PARTIALLY_FILLED,
        FILLED,
        CANCELLED,
    };
    // workflow: User submits order -> auth checks plus risk checks (reject order if fail) -> new order created (new) -> given sequence number -> order delivered to engine (accepted)

    using Symbol = std::array<char, 8>; // std::string takes up 24 bytes (metadata) instead of 8 (8 size, 8 pointer and 8 for capacity) + array has no heap allocation

    // String view is just a pointer to the string and a length, so it is 16 bytes (8 for pointer and 8 for length) instead of 24 bytes (metadata)
    constexpr Symbol make_symbol(std::string_view text) noexcept {
        Symbol symbol{};
        const auto length = std::min(text.size(), symbol.size());
        for (std::size_t i = 0; i < length; ++i) {
            symbol[i] = text[i];
        }
        return symbol;
    }

    constexpr std::string_view symbol_view(const Symbol &symbol) noexcept {
        std::size_t length = 0;
        while (length < symbol.size() && symbol[length] != '\0') {
            ++length;
        }
        return std::string_view(symbol.data(), length);
    }

    // lexicographical comparison of symbols
    struct SymbolLess{
        constexpr bool operator()(const Symbol &lhs, const Symbol &rhs) const noexcept {
            return std::lexicographical_compare(lhs.begin(), lhs.end(), rhs.begin(), rhs.end());
        }
    };

    // type is trivially copyable if it can be copied with memcpy, by copying its raw bytes
    // Ensures that there is no special copy constructor or assignment operator defined for the type, and that all of its members are also trivially copyable
    // trivally copyable types can be placed in a SPSC ring buffer
    static_assert(std::is_trivially_copyable_v<Price>, "Price must be trivially copyable");
    static_assert(std::is_trivially_copyable_v<Quantity>, "Quantity must be trivially copyable");
    static_assert(std::is_trivially_copyable_v<OrderId>, "OrderId must be trivially copyable");
    static_assert(std::is_trivially_copyable_v<SequenceNumber>, "SequenceNumber must be trivially copyable");
    static_assert(std::is_trivially_copyable_v<TimeStamp>, "TimeStamp must be trivially copyable");
    static_assert(std::is_trivially_copyable_v<ParticipantId>, "ParticipantId must be trivially copyable");
    static_assert(std::is_trivially_copyable_v<MatchId>, "MatchId must be trivially copyable");
    static_assert(std::is_trivially_copyable_v<Side>, "Side must be trivially copyable");
    static_assert(std::is_trivially_copyable_v<OrderType>, "OrderType must be trivially copyable");
    static_assert(std::is_trivially_copyable_v<OrderStatus>, "OrderStatus must be trivially copyable");
    static_assert(std::is_trivially_copyable_v<Symbol>, "Symbol must be trivially copyable");

    // some types can use 16 bits instead but we stick with 32 bits if we know that the compiler might add padding to ensure memory alignment
};
