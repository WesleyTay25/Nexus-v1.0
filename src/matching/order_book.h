

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <memory_resource>
#include <optional>
#include <span>
#include <unordered_map>

#include "core/memory_pool.h"
#include "core/recycling_buffer.h"
#include "core/types.h"
#include "matching/events.h"
#include "matching/level.h"


namespace Nexus::matching{
    // create mapping between order and orderid (OrderRecord)
    struct OrderRecord {
        Order *order{nullptr};
        core::OrderStatus last_status{core::OrderStatus::NEW};
    };

    static_assert(std::is_trivially_copyable_v<OrderRecord>);

    struct PriceLevelView {
        core::Price price{0};
        std::uint64_t quantity{0}; // sum of many orders, so wider than one order's quantity
    };

    static_assert(std::is_trivially_copyable_v<PriceLevelView>);

    template<std::size_t OrderCapacity = 1000000, 
    std::size_t LevelCapacity = 10'000, 
    std::size_t EventCapacity = 262'144,
    std::size_t StopCapacity = 65'536,
    std::size_t RetiredHistoryCapacity = 65'536> // how many finished order IDs we remember
    class OrderBook { // we will have two maps, one for bid and one for ask. Bid maps needs to be in descending order while ask maps needs to be in ascending order
        using BidMap = std::pmr::map<core::Price, Level *, std::greater<core::Price>>;
        using AskMap = std::pmr::map<core::Price, Level *, std::less<core::Price>>;
        // we need a multimap to map multiple identical Price levels to different orders
        // buy stops fire as the price rises so lowest trigger first, sell stops fire as the price falls so highest trigger first
        using StopBuyMap = std::pmr::multimap<core::Price, Order *, std::less<core::Price>>;
        using StopSellMap = std::pmr::multimap<core::Price, Order *, std::greater<core::Price>>;
        using OrderMap = std::pmr::unordered_map<core::OrderId, OrderRecord>; // Unordered map lookup function is O(1)
        
        // Each map takes its memory from its own RecyclingBuffer instead of the global heap (PMR lets a container use memory we supply)
        // We want to calculate the amount of memory that should be predetermined for each map
        // Freed nodes are reused, so this has to cover what is in a map at once, not everything ever added
        // Exception: empty price levels stay in bids_ and asks_, so those two still run out after about 2.6 * LevelCapacity different prices
        // All the maps we have are node based with each node containing around 64 bytes (key, value, 3 pointers)
        // We round it up to 128 bytes for each node as buffer for allocator's own chunk of bookkeeping and alignment rounding and other differences

        // Maps and Multimaps are implemented as Red Black Trees while unordered maps are implemented as hashtable
        // hashtable occupy more space as in addition to node, they also have a bucket array 
        static constexpr std::size_t ORDER_INDEX_ENTRIES = OrderCapacity + RetiredHistoryCapacity; // orders_ holds the live orders and the finished IDs we still remember
        static constexpr std::size_t ORDER_INDEX_BYTES = (ORDER_INDEX_ENTRIES * 128U) + (ORDER_INDEX_ENTRIES * 16U); // we allocate a bit more memory for Order as it is an unordered map
        static constexpr std::size_t LEVEL_INDEX_BYTES = LevelCapacity * 128U;
        static constexpr std::size_t STOP_INDEX_BYTES = StopCapacity * 128U;

        static_assert(RetiredHistoryCapacity > 0, "RetiredHistoryCapacity must be greater than 0");

        public:
        explicit OrderBook(core::Symbol symbol)
        : symbol_(symbol), 
        order_index_buffer_(ORDER_INDEX_BYTES), 
        bid_index_buffer_(LEVEL_INDEX_BYTES),
        ask_index_buffer_(LEVEL_INDEX_BYTES),
        stop_buy_index_buffer_(STOP_INDEX_BYTES),
        stop_sell_index_buffer_(STOP_INDEX_BYTES),
        bids_(std::greater<core::Price>{}, &bid_index_buffer_),
        asks_(std::less<core::Price>{}, &ask_index_buffer_),
        stop_buys_(&stop_buy_index_buffer_),
        stop_sells_(&stop_sell_index_buffer_),
        orders_(&order_index_buffer_),
        retired_ids_(std::make_unique<core::OrderId[]>(RetiredHistoryCapacity)),
        event_storage_(std::make_unique<Event[]>(EventCapacity)){
            orders_.reserve(ORDER_INDEX_ENTRIES); // size the bucket array once, so the hash table never has to grow in the middle of trading
        }

        OrderBook(const OrderBook &) = delete;
        OrderBook &operator=(const OrderBook &) = delete;
        OrderBook(OrderBook &&) = delete;
        OrderBook &operator=(OrderBook &&) = delete;

        std::span<const Event> add_order(
            core::OrderId order_id, 
            core::Side side, core::Price price,
            core::Quantity qty, core::OrderType order_type,
            core::TimeStamp timestamp, core::ParticipantId participant_id,
            core::Price trigger_price = 0, core::Quantity display_qty = 0)
            {
                reset_events(); // remove old events

                if (const auto reason = validate_new_order(order_id, side, price, qty, order_type, trigger_price, display_qty)) {
                    emit_rejected(timestamp, order_id, *reason); // adds to event storage
                    return events();
                }

                Order *order = order_pool_.allocate();
                if (order == nullptr) [[unlikely]] {
                    emit_rejected(timestamp, order_id, ReasonCode::ORDER_POOL_EXHAUSTED);
                    return events();
                }

                const core::Quantity peak_qty = order_type == core::OrderType::ICEBERG ? display_qty : 0U;

                order = std::construct_at(order, Order{
                                        .id = order_id,
                                        .side = side,
                                        .price = price,
                                        .quantity = qty,
                                        .original_quantity = qty,
                                        .display_quantity = qty,
                                        .hidden_quantity = 0,
                                        .peak_quantity = peak_qty,
                                        .timestamp = timestamp,
                                        .type = order_type,
                                        .status = core::OrderStatus::NEW,
                                        .participant_id = participant_id,
                                        .trigger_price = trigger_price,
                                    });

                prepare_visible_slice(*order);
                orders_.insert_or_assign(
                    order_id, 
                    OrderRecord{.order = order, .last_status = core::OrderStatus::NEW}
                );

                // matching logic
                execute_inbound_order(*order, timestamp, true); // shared lifecycle of 3 starting points (fresh inbound, stop triggered order, modify order)
                trigger_stop_orders(timestamp); // order may already be freed here, so don't touch it
                return events();
            }

        std::span<const Event> cancel_order(core::OrderId order_id, core::TimeStamp timestamp = 0) {
            reset_events();

            auto *order = find_active_order(order_id);
            if (order == nullptr) {
                emit_rejected(timestamp, order_id, lookup_reject_reason(order_id));
                return events();
            }

            const core::Quantity cancelled_qty = order->quantity;
            order->status = core::OrderStatus::CANCELLED;
            emit_cancelled(timestamp, order_id, cancelled_qty);
            retire_order(*order, core::OrderStatus::CANCELLED);
            return events();
        }

        std::span<const Event> modify_order( // we cannot change order types, only quantity and price
            core::OrderId order_id,
            core::Quantity new_qty,
            core::Price new_price,
            core::TimeStamp timestamp = 0)
        {
            // 1. Same price, smaller qty -> change on the spot
            // 2. Same price, same qty -> no op
            // 3. Price changes or qty increaes -> cancel and replace order
            reset_events();

            Order *order = find_active_order(order_id);
            if (order == nullptr){
                emit_rejected(timestamp, order_id, lookup_reject_reason(order_id));
                return events();
            }
            if (order->is_stop_order()) { // for this project we make stop orders immutable
            emit_rejected(timestamp, order_id, ReasonCode::INVALID_MODIFICATION);
            return events();
            }

            if (new_qty == 0) {
            emit_rejected(timestamp, order_id, ReasonCode::ZERO_QUANTITY);
            return events();
            }

            if (new_price <= 0) {
            emit_rejected(timestamp, order_id, ReasonCode::NONPOSITIVE_PRICE);
            return events();
            }

            if (new_price == order->price && new_qty < order->quantity) { // case 1
            reduce_order_quantity(*order, new_qty, timestamp);
            return events();
            }

            if (new_price == order->price && new_qty == order->quantity) { // case 2 
            return events();
            }

            // checked before we cancel anything, so a rejected modify leaves the original order untouched
            if (order->type == core::OrderType::POST_ONLY && would_cross(order->side, new_price)) {
                emit_rejected(timestamp, order_id, ReasonCode::POST_ONLY_WOULD_CROSS);
                return events();
            }

            // case 3
            const core::Side side = order->side;
            const core::OrderType type = order->type;
            const core::ParticipantId participant_id = order->participant_id;
            const core::Price trigger_price = order->trigger_price;
            const core::Quantity peak_qty = order->peak_quantity;

            emit_cancelled(timestamp, order_id, order->quantity);
            release_order(*order, core::OrderStatus::CANCELLED); // not retire_order, this ID is about to be live again

            // create new order
            Order *replacement = order_pool_.allocate();
            if (replacement == nullptr) [[unlikely]] { // can't really happen, we just gave a slot back
                remember_retired(order_id);
                emit_rejected(timestamp, order_id, ReasonCode::ORDER_POOL_EXHAUSTED);
                return events();
            }

            replacement = std::construct_at(replacement, Order{
                                                .id = order_id,
                                                .side = side,
                                                .price = new_price,
                                                .quantity = new_qty,
                                                .original_quantity = new_qty,
                                                .display_quantity = new_qty,
                                                .hidden_quantity = 0,
                                                .peak_quantity = peak_qty,
                                                .timestamp = timestamp,
                                                .type = type,
                                                .status = core::OrderStatus::NEW,
                                                .participant_id = participant_id,
                                                .trigger_price = trigger_price,
                                            });

            prepare_visible_slice(*replacement);
            orders_[order_id] = OrderRecord{.order = replacement, .last_status = core::OrderStatus::NEW};

            execute_inbound_order(*replacement, timestamp, true);
            trigger_stop_orders(timestamp);
            return events();
        }

        // ------------------ READ-ONLY VIEWS (tests, benchmarks, market data) ------------------------------

        // these two point into the level pool, so don't keep them past the next order
        [[nodiscard]] const Level *best_bid() const noexcept { return best_bid_; }
        [[nodiscard]] const Level *best_ask() const noexcept { return best_ask_; }
        [[nodiscard]] std::size_t live_orders() const noexcept { return order_pool_.in_use(); }
        [[nodiscard]] std::size_t live_levels() const noexcept { return level_pool_.in_use(); }

        // fills out with visible depth, best price first, and returns how many levels were written
        std::size_t copy_levels(core::Side side, std::span<PriceLevelView> out) const noexcept {
            const auto copy = [&out](const auto &levels) {
                std::size_t count = 0;
                for (const auto &[price, level] : levels) {
                    if (count == out.size()) { break; }
                    if (level == nullptr) { continue; }
                    out[count++] = {.price = price, .quantity = level->total_quantity};
                }
                return count;
            };
            return side == core::Side::BUY ? copy(bids_) : copy(asks_);
        }

        // ------------------ INTERNAL METHODS ------------------------------

        private:
        void reset_events() noexcept { event_count_ = 0;}

        // numbers events within this book only, so books never share a counter (no locks or atomics once symbols run on different threads)
        [[nodiscard]] core::SequenceNumber next_sequence() noexcept { return ++sequence_; }
        
        [[nodiscard]] std::span<const Event> events() const {
            return std::span<const Event>(event_storage_.get(), event_count_);
        };

        [[nodiscard]] const Level *opposite_best_level(core::Side side) const noexcept {
            return side == core::Side::BUY ? best_ask_ : best_bid_;
        }

        [[nodiscard]] static bool allows_resting(core::OrderType type) noexcept {
            return type == core::OrderType::LIMIT || type == core::OrderType::GTC ||
            type == core::OrderType::ICEBERG ||
            type == core::OrderType::POST_ONLY ||
            type == core::OrderType::STOP_LIMIT;
        }

        [[nodiscard]] bool would_cross(core::Side side, core::Price price) const noexcept {
            const Level *best_opposite = opposite_best_level(side);
            if (best_opposite == nullptr) { return false; }
            if (side == core::Side::BUY) { return best_opposite->price <= price; }
            return best_opposite->price >= price;
        }

        // counts hidden iceberg quantity too, because matching will trade through it
        [[nodiscard]] core::Quantity available_liquidity(core::Side side, core::Price limit_price) const noexcept {
            std::uint64_t available = 0;
            if (side == core::Side::BUY) {
                for (const auto &[price, level] : asks_){
                    if (level == nullptr) { continue; }
                    if (price > limit_price){ break; }
                    available += level->total_quantity + level->hidden_quantity;
                }
            }
            else {
                for (const auto &[price, level] : bids_){
                    if (level == nullptr) { continue; }
                    if (price < limit_price){ break; }
                    available += level->total_quantity + level->hidden_quantity;
                } 
            }
            return static_cast<core::Quantity>(std::min<std::uint64_t>(available, std::numeric_limits<core::Quantity>::max()));
        }

        [[nodiscard]] Order *find_active_order(core::OrderId order_id) noexcept {
            const auto it = orders_.find(order_id);
            if (it == orders_.end()) {
                return nullptr;
            }
            return it->second.order;
        }

        [[nodiscard]] ReasonCode lookup_reject_reason(core::OrderId order_id) const noexcept {
            const auto it = orders_.find(order_id);
            if (it == orders_.end()){
                return ReasonCode::ORDER_NOT_FOUND;
            }
            return ReasonCode::ORDER_NOT_ACTIVE;
        }

        [[nodiscard]] std::optional<ReasonCode> validate_new_order(
            core::OrderId order_id, core::Side side, core::Price price,
            core::Quantity qty, core::OrderType order_type, 
            core::Price trigger_price, core::Quantity display_qty) const noexcept{

                if (qty == 0) {
                    return ReasonCode::ZERO_QUANTITY;
                }
                if (orders_.contains(order_id)) {
                    return ReasonCode::DUPLICATE_ORDER_ID;
                }

                const bool requires_limit_price =
                order_type == core::OrderType::LIMIT ||
                order_type == core::OrderType::IOC ||
                order_type == core::OrderType::FOK ||
                order_type == core::OrderType::GTC ||
                order_type == core::OrderType::STOP_LIMIT ||
                order_type == core::OrderType::ICEBERG ||
                order_type == core::OrderType::POST_ONLY;

                if (requires_limit_price && price <= 0){
                    return ReasonCode::NONPOSITIVE_PRICE;
                }

                if ((order_type == core::OrderType::STOP || order_type == core::OrderType::STOP_LIMIT) && trigger_price <= 0) {
                    return ReasonCode::NONPOSITIVE_PRICE;
                }

                // checked here, before the order takes a pool slot. Each side has its own limit
                if ((order_type == core::OrderType::STOP || order_type == core::OrderType::STOP_LIMIT) &&
                    (side == core::Side::BUY ? stop_buys_.size() : stop_sells_.size()) >= StopCapacity) {
                    return ReasonCode::STOP_BOOK_FULL;
                }

                if ((order_type == core::OrderType::ICEBERG) && (display_qty == 0 || display_qty > qty)) {
                    return ReasonCode::INVALID_ICEBERG_DISPLAY;
                }

                if (order_type == core::OrderType::MARKET && opposite_best_level(side) == nullptr) {
                    return ReasonCode::BOOK_EMPTY;
                }

                if (order_type == core::OrderType::POST_ONLY && would_cross(side, price)) {
                    return ReasonCode::POST_ONLY_WOULD_CROSS;
                }
                
                if (order_type == core::OrderType::FOK && available_liquidity(side, price) < qty) {
                    return ReasonCode::FOK_INSUFFICIENT_LIQUIDITY;
                }

                return std::nullopt;
            }

        void replenish_iceberg(Order &order, core::TimeStamp event_timestamp){
            Level *level = order.parent_level; // we find the price level the order is at
            if (level == nullptr) { return; }
            level->remove_order(&order); // remove order from queue
            order.timestamp = event_timestamp;
            const core::Quantity replenished = std::min(order.hidden_quantity, order.peak_quantity);
            order.hidden_quantity -= replenished;
            order.display_quantity = replenished;
            level->add_order(&order); // add back replenished order back to queue
            emit_rested(event_timestamp, order);
        }

        void refresh_best_level(core::Side side) noexcept { // we have update next best price level after a trade
            if (side == core::Side::BUY){
                best_bid_ = first_active_level(bids_);
            }
            else {
                best_ask_ = first_active_level(asks_);
            }
        }

        template<typename LevelMap>
        [[nodiscard]] static Level * first_active_level(const LevelMap &levels) noexcept { // finds best price level
            for (const auto &[price, level] : levels){
                (void)price; // price may not exist -> we tell compiler not to worry
                if (level != nullptr) { return level; }
            }
            return nullptr;
        }

        // returns false if the order needs a new price level but all LevelCapacity levels are in use. The book is then unchanged
        [[nodiscard]] bool insert_order(Order *order){
            Level *level = find_or_create_level(order->side, order->price); 
            if (level == nullptr) [[unlikely]] {
                return false;
            }
            level->add_order(order);
            if (order->side == core::Side::BUY){
                if (best_bid_ == nullptr || level->price > best_bid_->price){ // if new buy order (price level) is better than current best bid
                    best_bid_ = level;
                }
            }
            else {
                if (best_ask_ == nullptr || level->price < best_ask_->price){
                    best_ask_ = level;
                }
            }
            return true;
        }

        [[nodiscard]] Level *find_or_create_level(core::Side side, core::Price price){
            if (side == core::Side::BUY){
                return find_or_create_level_impl(bids_, price);
            }
            else {
                return find_or_create_level_impl(asks_, price);
            }
        }

        template<typename LevelMap>
        [[nodiscard]] Level *find_or_create_level_impl(LevelMap &levels, core::Price price){
            const auto level_it = levels.find(price);
            if (level_it != levels.end()){ // found a price level of matching price
                if(level_it->second != nullptr){ // price level has actual contents then just return the pointer to the price level
                    return level_it->second;
                }

                Level *recycled_level = allocate_level(price); // in this case, the price level has been deactivated so we activate again
                level_it->second = recycled_level;
                return recycled_level;
            }

            // price level not in level pool at all, we create a new price 
            Level *level = allocate_level(price);
            if (level == nullptr ){
                return nullptr;
            }

            levels.emplace(price, level);
            return level;
        }

        [[nodiscard]] Level *allocate_level(core::Price price) noexcept {
            Level *level = level_pool_.allocate();
            if (level == nullptr){
                return nullptr;
            }
            return std::construct_at(level, Level{
                                        .price = price,
                                        .total_quantity = 0,
                                        .order_count = 0,
                                        .head = nullptr,
                                        .tail = nullptr,
                                    });
        }

        // the order is finished for good: free it, but remember its ID for a while
        void retire_order(Order &order, core::OrderStatus terminal_status, bool refresh_best = true){
            const core::OrderId order_id = order.id; // copy it first, release_order frees the order
            release_order(order, terminal_status, refresh_best);
            remember_retired(order_id);
        }

        // Keeps the last RetiredHistoryCapacity finished IDs and forgets the oldest, so orders_ stops growing
        // retired_ids_ is a ring buffer: once full, the next slot to write always holds the oldest ID
        // An ID in here is never live: a remembered ID can't be reused, and a modify doesn't come through here
        void remember_retired(core::OrderId order_id){
            if (retired_count_ == RetiredHistoryCapacity){
                orders_.erase(retired_ids_[retired_next_]);
            }
            else {
                ++retired_count_;
            }
            retired_ids_[retired_next_] = order_id;
            retired_next_ = (retired_next_ + 1U) % RetiredHistoryCapacity;
        }

        // takes the order out of its price level or stop map and gives its memory back
        void release_order(Order &order, core::OrderStatus terminal_status, bool refresh_best = true){
            bool removed_best_level = false;
            if (order.parent_level != nullptr) { // if price level still remains, we remove order from price level
                Level *level = order.parent_level;
                level->remove_order(&order);
                if (level->is_empty()){ // if price level is gone, we have removed the best price level which prompts us to update the second best price level
                    removed_best_level = order.side == core::Side::BUY ? best_bid_ == level : best_ask_ == level;
                    deactivate_level(order.side, level->price, level);
                }
            } else if (order.is_stop_order()){ // if order is a stop order, we have to remove it from the stop orders map
                erase_stop_reference(order);
            }

            orders_[order.id] = OrderRecord{.order = nullptr, .last_status = terminal_status}; // update orderrecord
            const core::Side side = order.side; // copy it first prevent accessing freed memory
            order_pool_.deallocate(&order);
            if (refresh_best && removed_best_level) {
                refresh_best_level(side); // if the best level is gone, we update second best price level
            }
        }

        void deactivate_level(core::Side side, core::Price price, Level *level) noexcept {
            if (side == core::Side::BUY){
                auto level_it = bids_.find(price);
                if (level_it != bids_.end()){
                    level_it->second = nullptr;
                }
            } else {
                auto level_it = asks_.find(price);
                if (level_it != asks_.end()){
                    level_it->second = nullptr;
                }
            }
            level_pool_.deallocate(level);
        }

        void execute_trade_slice(Order &aggressor, Order &passive, core::Quantity trade_quantity, core::TimeStamp event_timestamp, core::Price &last_fill_price){
            const core::Price trade_price = passive.price;
            last_fill_price = trade_price;
            last_trade_price_ = trade_price;

            // updates quantity
            aggressor.quantity -= trade_quantity;
            passive.quantity -= trade_quantity;
            passive.display_quantity -= trade_quantity;
            passive.parent_level->total_quantity -= trade_quantity;

            emit_trade(event_timestamp, aggressor, passive, trade_price, trade_quantity);
            emit_passive_fill_state(event_timestamp, passive, trade_quantity, trade_price);

            if (passive.quantity == 0) { // fully filled
                retire_order(passive, core::OrderStatus::FILLED, false); // once order is done, we remvoe it from memory 
            }
            else if (passive.display_quantity == 0 && passive.hidden_quantity != 0){ // iceberg
                replenish_iceberg(passive, event_timestamp);
            }
            else { // partial fill
                passive.status = core::OrderStatus::PARTIALLY_FILLED;
                orders_[passive.id].last_status = passive.status;
            }
        }
        
        [[nodiscard]] static bool is_marketable(const Order &aggressor, core::Price resting_price) noexcept {
            if(aggressor.type == core::OrderType::MARKET){ // market orders are marketable
                return true;
            }

            // checks whether the price is right and willing to be traded
            if(aggressor.side == core::Side::BUY){
                return aggressor.price >= resting_price; // BUY
            }

            return aggressor.price <= resting_price; // SELL
        }

        // Called only after the incoming order has completely finished (filled, rested or cancelled)
        // If stops fired while its remainder was still waiting to rest, a stop limit could rest at a price that crosses it
        void trigger_stop_orders(core::TimeStamp event_timestamp) {
            if (last_trade_price_ == 0) { return; } // nothing has traded yet, so there is no price to compare with

            // One stop per pass: it finishes completely, then we look again because its trades may have moved the last price
            // This is what makes a long cascade a loop instead of recursion
            // O(KlogN) where K is number of triggered stops while N is number of parked stops
            while (true) {
                Order *order = nullptr;
                // buy stops go before sell stops when both are ready
                if (!stop_buys_.empty() && stop_buys_.begin()->first <= last_trade_price_) {
                    order = stop_buys_.begin()->second;
                    stop_buys_.erase(stop_buys_.begin());
                }
                else if (!stop_sells_.empty() && stop_sells_.begin()->first >= last_trade_price_) {
                    order = stop_sells_.begin()->second;
                    stop_sells_.erase(stop_sells_.begin());
                }
                else {
                    return; // no stop is ready
                }
                activate_stop_order(*order, event_timestamp);
            }
        }

        void activate_stop_order(Order &order, core::TimeStamp event_timestamp){ // we change the type of order from stop to either market or limit order and execute the inbound order (whole process)
            order.timestamp = event_timestamp;
            if (order.type == core::OrderType::STOP){
                order.type = core::OrderType::MARKET;
                order.price = 0;
            }
            else {
                order.type = core::OrderType::LIMIT;
            }

            execute_inbound_order(order, event_timestamp, false);
        }

        template <typename LevelMap>
        void match_against_levels(Order &aggressor, LevelMap &levels, core::Side resting_side, core::TimeStamp event_timestamp, core::Price &last_fill_price){
            for (auto level_it = levels.begin(); level_it != levels.end() && aggressor.quantity > 0; ++level_it){ // levels are already sorted to appropriate context
                if (level_it->second == nullptr) { continue; }
                if (!is_marketable(aggressor, level_it->first)) { break;} // if aggressor is unable to trade the best price level, quit loop

                // each price level has a FIFO queue, keep trading with its oldest order
                // filling the last order also frees the level and sets the map entry to nullptr, so we check the map every time instead of holding on to a Level pointer
                while (aggressor.quantity > 0 && level_it->second != nullptr){
                    Order &passive = *level_it->second->front();
                    const core::Quantity trade_quantity = std::min(aggressor.quantity, passive.display_quantity); // never 0, an iceberg is refilled as soon as its visible part runs out
                    execute_trade_slice(aggressor, passive, trade_quantity, event_timestamp, last_fill_price); // execute trade now
                }
            }

            // runs once, after the whole sweep: doing this per level rescans the map after every level (very slow on big sweeps)
            refresh_best_level(resting_side);
        }
        
        void match(Order &aggressor, core::TimeStamp event_timestamp, core::Price &last_fill_price){
            const Level *best_opposite = opposite_best_level(aggressor.side);
            if(best_opposite == nullptr || !is_marketable(aggressor, best_opposite->price)){ // some orders are resting but arent marketable (stop orders)
                return;
            }

            if (aggressor.side == core::Side::BUY){
                match_against_levels(aggressor, asks_, core::Side::SELL, event_timestamp, last_fill_price); // for buy, 
            }
            else {
                match_against_levels(aggressor, bids_, core::Side::BUY, event_timestamp, last_fill_price); // for sell
            }
        }

        void execute_inbound_order(Order &order, core::TimeStamp event_timestamp, bool emit_accept_event){ // the first step in the process

            if(emit_accept_event){ // log accepted event
                order.status = core::OrderStatus::ACCEPTED;
                emit_accepted(event_timestamp, order);
            }

            if(order.is_stop_order()){ // stop orders must be rested and parked into order book, should not be immediately traded
                park_stop_order(order);
                orders_[order.id].last_status = core::OrderStatus::ACCEPTED;
                return;
            }

            const core::Quantity original_qty = order.quantity;
            core::Price last_fill_price = 0; // indicator for stop orders
            match(order, event_timestamp, last_fill_price); // start matching the orders

            const core::Quantity total_filled = original_qty - order.quantity;
            if (total_filled > 0){ // if order isnt completely filled
                emit_aggressor_fill_state(event_timestamp, order, total_filled, last_fill_price);
            }

            if (order.quantity == 0){  // order completely filled
                retire_order(order, core::OrderStatus::FILLED);
                return;
            }

            // order partially filled or order cannot be matched --> rest order in order book

            if (allows_resting(order.type)){ // add resting orders into orderbook but they must be allowed to rest
                prepare_visible_slice(order);
                if (insert_order(&order)) [[likely]] {
                    emit_rested(event_timestamp, order);
                    order.status = total_filled > 0 ? core::OrderStatus::PARTIALLY_FILLED : core::OrderStatus::ACCEPTED;
                    orders_[order.id].last_status = order.status;
                    return;
                }
            }

            // if cannot be rested (not allowed to, or no price level is free), we have to cancel the order
            emit_cancelled(event_timestamp, order.id, order.quantity);
            retire_order(order, core::OrderStatus::CANCELLED);
        };
        
        void prepare_visible_slice(Order &order) noexcept { // updates display and hidden quantity in case of iceberg order
            if (order.type != core::OrderType::ICEBERG) {
                // kinda redudant but ok
                order.display_quantity = order.quantity;
                order.hidden_quantity = 0;
                return;
            }
            order.display_quantity = std::min(order.quantity, order.peak_quantity);
            order.hidden_quantity = order.quantity - order.display_quantity;
        }

        void erase_stop_reference(const Order &order){
            if (order.side == core::Side::BUY){
                erase_stop(stop_buys_, order);
            }
            else {
                erase_stop(stop_sells_, order);
            }
        }

        template <typename StopMap> // the two stop maps sort differently, so they are different types
        static void erase_stop(StopMap &stops, const Order &order){
            const auto [first, last] = stops.equal_range(order.trigger_price);
            for (auto it = first; it != last; ++it){
                if (it->second == &order){
                    stops.erase(it);
                    return;
                }
            }
        }

        void park_stop_order(Order &order){
            if (order.side == core::Side::BUY){
                stop_buys_.emplace(order.trigger_price, &order);
            }
            else {
                stop_sells_.emplace(order.trigger_price, &order);
            }
        }

        void reduce_order_quantity(Order &order, core::Quantity new_quantity, core::TimeStamp event_timestamp){
            const core::Quantity reduction = order.quantity - new_quantity;
            order.quantity = new_quantity;

            if(order.type == core::OrderType::ICEBERG){
                core::Quantity remaining_reduction = reduction;
                const core::Quantity hidden_reduction = std::min(remaining_reduction, order.hidden_quantity);
                order.hidden_quantity -= hidden_reduction;
                if (order.parent_level != nullptr){
                    order.parent_level->hidden_quantity -= hidden_reduction; // keep the level total in step
                }
                remaining_reduction -= hidden_reduction;

                if(remaining_reduction > 0){
                    order.display_quantity -= remaining_reduction;
                    if (order.parent_level != nullptr){
                        order.parent_level->total_quantity -= remaining_reduction;
                    }
                }
            } else {
                order.display_quantity = new_quantity;
                if (order.parent_level != nullptr){
                    order.parent_level->total_quantity -= reduction;
                }
            }

            orders_[order.id].last_status = core::OrderStatus::ACCEPTED;

            emit_reduced(event_timestamp, order); // always answer the owner, even if only hidden quantity changed
        }

        // -------------------------- EMIT EVENTS -------------------------------

        void push_event(const Event &event) noexcept {
            if (event_count_ >= EventCapacity) [[unlikely]] {
                std::abort();
            }
            event_storage_[event_count_++] = event;
        }

        void emit_reduced(core::TimeStamp timestamp, const Order &order) {
            push_event(Event::make(OrderReduced{
            .sequence_number = next_sequence(),
            .timestamp = timestamp,
            .order_id = order.id,
            .new_quantity = order.quantity,
            .display_quantity = order.display_quantity,
            }));
        }

        void emit_rested(core::TimeStamp timestamp, const Order &order) {
            push_event(Event::make(OrderRested{
                .sequence_number = next_sequence(),
                .timestamp = timestamp,
                .order_id = order.id,
                .symbol = symbol_,
                .side = order.side,
                .price = order.price,
                .quantity = order.display_quantity,
            }));
        }

        void emit_trade(core::TimeStamp timestamp, const Order &aggressor, const Order &passive, core::Price price, core::Quantity qty) {
            const core::OrderId buy_order_id =
            aggressor.side == core::Side::BUY ? aggressor.id : passive.id;
            const core::OrderId sell_order_id =
            aggressor.side == core::Side::SELL ? aggressor.id : passive.id;

            push_event(Event::make(Trade{
                .sequence_number = next_sequence(),
                .timestamp = timestamp,
                .match_id = next_match_id_++,
                .symbol = symbol_,
                .buy_order_id = buy_order_id,
                .sell_order_id = sell_order_id,
                .price = price,
                .quantity = qty,
            }));
        }

        void emit_passive_fill_state(core::TimeStamp timestamp, const Order &passive, core::Quantity filled_qty, core::Price price) {
            if (passive.quantity == 0) {
                push_event(Event::make(OrderFilled{
                .sequence_number = next_sequence(),
                .timestamp = timestamp,
                .order_id = passive.id,
                .filled_quantity = filled_qty,
                .price = price,
            }));
                return;
            }

            push_event(Event::make(OrderPartiallyFilled{
                .sequence_number = next_sequence(), 
                .timestamp = timestamp,
                .order_id = passive.id,
                .filled_quantity = filled_qty,
                .remaining_quantity = passive.quantity,
                .price = price,
            }));
        }

        void emit_aggressor_fill_state(core::TimeStamp timestamp, const Order &aggressor, core::Quantity total_filled, core::Price last_fill_price) {
            if (aggressor.quantity == 0) {
                push_event(Event::make(OrderFilled{
                    .sequence_number = next_sequence(),
                    .timestamp = timestamp,
                    .order_id = aggressor.id,
                    .filled_quantity = total_filled,
                    .price = last_fill_price,
            }));
            return;
            }

            push_event(Event::make(OrderPartiallyFilled{
                .sequence_number = next_sequence(),
                .timestamp = timestamp,
                .order_id = aggressor.id,
                .filled_quantity = total_filled,
                .remaining_quantity = aggressor.quantity,
                .price = last_fill_price,
            }));
        }

        void emit_accepted(core::TimeStamp timestamp, const Order &order){
            push_event(Event::make(OrderAccepted{
                .sequence_number = next_sequence(),
                .timestamp = timestamp,
                .order_id = order.id,
                .symbol = symbol_,
                .side = order.side,
                .price = order.type == core::OrderType::STOP ? order.trigger_price : order.price,
                .quantity = order.quantity,
                .order_type = order.type
            }));
        }
        
        void emit_rejected(core::TimeStamp timestamp, core::OrderId order_id, ReasonCode reason) {
            push_event(Event::make(OrderRejected{
                .sequence_number = next_sequence(),
                .timestamp = timestamp,
                .order_id = order_id,
                .reason_code = reason,
            }));
        }

        void emit_cancelled(core::TimeStamp timestamp, core::OrderId order_id, core::Quantity cancelled_qty) {
            push_event(Event::make(OrderCancelled{
                .sequence_number = next_sequence(),
                .timestamp = timestamp,
                .order_id = order_id,
                .cancelled_quantity = cancelled_qty,
            }));
        }

        core::Symbol symbol_{};
        
        core::RecyclingBuffer order_index_buffer_;
        core::RecyclingBuffer bid_index_buffer_;
        core::RecyclingBuffer ask_index_buffer_;
        core::RecyclingBuffer stop_buy_index_buffer_;
        core::RecyclingBuffer stop_sell_index_buffer_;

        BidMap bids_;
        AskMap asks_;
        StopBuyMap stop_buys_;
        StopSellMap stop_sells_;
        OrderMap orders_;

        Level *best_bid_{nullptr};
        Level *best_ask_{nullptr};

        core::MemoryPool<Order, OrderCapacity> order_pool_{};
        core::MemoryPool<Level, LevelCapacity> level_pool_{};

        std::unique_ptr<core::OrderId[]> retired_ids_; // ring buffer of finished order IDs
        std::size_t retired_count_{0};
        std::size_t retired_next_{0};

        std::unique_ptr<Event[]> event_storage_;
        std::size_t event_count_{0};

        core::SequenceNumber sequence_{0}; // last number handed out, so the first event is 1 and 0 means no events yet
        core::MatchId next_match_id_{1};
        core::Price last_trade_price_{0};
    };
};
