// symbol router to route symbol to respective order book 

#pragma once

#include <map>
#include <memory>
#include <span>

#include "core/types.h"
#include "matching/order_book.h"

namespace Nexus::matching {

    enum class RequestAction: std::uint8_t {
        ADD,
        CANCEL,
        MODIFY,
    };

    struct InboundOrder {
        RequestAction action{RequestAction::ADD};
        core::Symbol symbol{};
        core::OrderId order_id{0};
        core::Side side{core::Side::BUY};
        core::Price price{0};
        core::Quantity quantity{0};
        core::OrderType order_type{core::OrderType::LIMIT};
        core::TimeStamp timestamp{0};
        core::ParticipantId participant_id{0};
        core::Price trigger_price{0};
        core::Quantity display_quantity{0};
        std::uint32_t request_token{0};
    };

    static_assert(std::is_trivially_copyable_v<RequestAction>);
    static_assert(std::is_trivially_copyable_v<InboundOrder>);


    template <
    std::size_t OrderCapacity = 1'000'000, std::size_t LevelCapacity = 10'000,
    std::size_t EventCapacity = 262'144, std::size_t StopCapacity = 65'536,
    std::size_t RetiredHistoryCapacity = 65'536>

    class MatchingEngine{
        public:
        using Book = OrderBook<OrderCapacity, LevelCapacity, EventCapacity, StopCapacity, RetiredHistoryCapacity>; // public so tests can name the type find_book() returns

        // the only place books are created. Call it at startup for every tradable symbol, a book reserves a lot of memory so this must stay off the hot path
        void prepare_symbol(std::span<const core::Symbol> symbols){
            for (const core::Symbol &symbol : symbols){
                auto [book_it, inserted] = books_.try_emplace(symbol, nullptr);
                if (inserted) { // preparing the same symbol twice keeps the first book
                    book_it->second = std::make_unique<Book>(symbol);
                }
            }
        }

        std::span<const Event> process_order(const InboundOrder &order){
            const auto book_it = books_.find(order.symbol);
            if (book_it == books_.end()) [[unlikely]] {
                return reject_unknown_symbol(order);
            }

            Book &book = *book_it->second;
            switch (order.action){
                case RequestAction::ADD:
                    return book.add_order(order.order_id, order.side, order.price, order.quantity,
                    order.order_type, order.timestamp,
                    order.participant_id, order.trigger_price,
                    order.display_quantity);

                case RequestAction::CANCEL:
                    return book.cancel_order(order.order_id, order.timestamp);

                case RequestAction::MODIFY:
                    return book.modify_order(order.order_id, order.quantity, order.price, order.timestamp);
            }
            
            return {};
        }

        [[nodiscard]] const Book * find_book(const core::Symbol symbol) const noexcept {
            const auto book_it = books_.find(symbol);
            if (book_it == books_.end()){
                return nullptr;
            }
            return book_it->second.get();
        }

        private:
        // sequence numbers belong to a book and there is no book here, so this event carries 0 (books start at 1)
        std::span<const Event> reject_unknown_symbol(const InboundOrder &order) noexcept {
            unknown_symbol_event_ = Event::make(OrderRejected{
                .sequence_number = 0,
                .timestamp = order.timestamp,
                .order_id = order.order_id,
                .reason_code = ReasonCode::UNKNOWN_SYMBOL,
            });
            return {&unknown_symbol_event_, 1};
        }

        std::map<core::Symbol, std::unique_ptr<Book>, core::SymbolLess> books_; // map symbol to order books lexicographically sorted
        Event unknown_symbol_event_{}; // storage for the one event that does not come from a book
    };

}
