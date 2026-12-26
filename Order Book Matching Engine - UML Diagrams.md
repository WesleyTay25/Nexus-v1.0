# Order Book Matching Engine: UML Diagrams

Visual companion to the [Architectural Decision Guide](Order%20Book%20Matching%20Engine%20-%20Architectural%20Decision%20Guide.md). The guide explains **why** each decision was made; these diagrams show **how the pieces fit together** and **how a request flows through them**.

The diagrams are written in [Mermaid](https://mermaid.js.org/), so GitHub renders them directly. In VS Code, install a Mermaid preview extension to see them.

**Status:** Part 1 (matching engine) is built. Components drawn with a **dashed border** are planned for later parts and don't exist yet.

---

## 1. Component diagram: the whole system

Who talks to whom, and which thread each part runs on.

```mermaid
flowchart LR
    subgraph CLIENTS["Clients"]
        TERM["terminal<br/>(tools/terminal.cpp)"]
        BOT["liquidity bot<br/>(tools/liquidity.cpp)"]
    end

    subgraph NET["Network thread (Part 2)"]
        GW["Gateway + Sessions<br/>TCP, binary protocol"]
    end

    INQ[["SPSCQueue&lt;InboundOrder&gt;<br/>lock-free, 1 writer, 1 reader"]]

    subgraph ENG["Engine thread"]
        ME["MatchingEngine<br/>symbol router"]
        OB1["OrderBook<br/>symbol A"]
        OB2["OrderBook<br/>symbol B"]
        OBN["OrderBook<br/>... one per symbol"]
    end

    OUTQ[["SPSCQueue&lt;Event&gt;"]]

    subgraph OUT["Output threads (later parts)"]
        MD["Market data<br/>publisher"]
        JR["Journal<br/>(event log, replay)"]
        ACK["Client acks<br/>and fills"]
    end

    TERM -- "orders over TCP" --> GW
    BOT -- "orders over TCP" --> GW
    GW -- "push InboundOrder" --> INQ
    INQ -- "pop InboundOrder" --> ME
    ME -- "process_order()<br/>by symbol" --> OB1
    ME --> OB2
    ME --> OBN
    OB1 -- "std::span&lt;const Event&gt;" --> ME
    ME -- "push Event" --> OUTQ
    OUTQ --> MD
    OUTQ --> JR
    OUTQ --> ACK
    ACK -. "TCP replies" .-> GW

    classDef planned stroke-dasharray: 6 4
    class TERM,BOT,GW,INQ,OUTQ,MD,JR,ACK planned
```

**How to read it**

| Component | File | Role |
|---|---|---|
| Gateway + Sessions | *Part 2* | accepts TCP connections, decodes binary messages into `InboundOrder` |
| `SPSCQueue<InboundOrder>` | `core/spsc_queue.h` | hands requests from the network thread to the engine thread with no locks (guide 4) |
| `MatchingEngine` | `matching/matching_engine.h` | looks up the book for the request's symbol and calls add / cancel / modify (guide 13) |
| `OrderBook` | `matching/order_book.h` | one per symbol; owns every order, level and index for that symbol (guide 9–12) |
| `SPSCQueue<Event>` | `core/spsc_queue.h` | carries the results out of the engine thread |
| Market data / Journal / Acks | *later parts* | publish prices, write the event log for replay (guide 8.1), tell clients what happened |

- The **engine thread owns all order book state**. Nothing else touches a book, so the books need no locks (guide 3.9).
- Data crosses threads **only through SPSC queues**, as copied, trivially copyable structs (`InboundOrder`, `Event`), never as pointers.
- The SPSC queue class exists already (`core/spsc_queue.h`), but it isn't connected to the engine yet. That's why the queues are drawn dashed.

---

## 2. Component diagram: inside one `OrderBook`

What a single book owns, and what points to what.

```mermaid
flowchart TB
    API["Public API<br/>add_order() · cancel_order() · modify_order()<br/>returns std::span&lt;const Event&gt;"]

    subgraph IDX["Indexes (std::pmr containers)"]
        BIDS["bids_<br/>pmr::map&lt;Price, Level*&gt;<br/>highest first"]
        ASKS["asks_<br/>pmr::map&lt;Price, Level*&gt;<br/>lowest first"]
        STOPS["stop_buys_ · stop_sells_<br/>pmr::multimap&lt;Price, Order*&gt;<br/>keyed by trigger price"]
        ORDERS["orders_<br/>pmr::unordered_map&lt;OrderId, OrderRecord&gt;"]
    end

    subgraph MEM["Memory, all reserved at startup"]
        BUF["RecyclingBuffer × 5<br/>backs the 5 index containers"]
        OPOOL["MemoryPool&lt;Order&gt;<br/>OrderCapacity slots"]
        LPOOL["MemoryPool&lt;Level&gt;<br/>LevelCapacity slots"]
        EVT["event_storage_<br/>Event[EventCapacity]"]
    end

    BEST["best_bid_ · best_ask_<br/>cached Level*"]
    LVL["Level<br/>price, order_count<br/>total_quantity (visible), hidden_quantity<br/>head → … → tail"]
    ORD["Order<br/>id, side, price, quantities, type, status<br/>prev · next · parent_level"]

    API --> IDX
    API --> EVT
    BIDS -- "price → Level*<br/>(nullptr when empty)" --> LVL
    ASKS -- "price → Level*" --> LVL
    BEST -- "points at the best" --> LVL
    LVL -- "intrusive FIFO list<br/>head / tail" --> ORD
    ORD -- "parent_level" --> LVL
    STOPS -- "parked stop orders" --> ORD
    ORDERS -- "OrderRecord.order<br/>(nullptr once finished)" --> ORD

    BUF -. "allocates nodes for" .-> IDX
    OPOOL -. "slots hold" .-> ORD
    LPOOL -. "slots hold" .-> LVL
```

**How to read it**
- **Solid arrows** are pointers the book follows at runtime. **Dashed arrows** show where the memory comes from.
- An `Order` is reachable three ways: through its price level's list (for matching), through `orders_` by ID (for cancel and modify), or through a stop map while it waits to trigger.
- `parent_level` points back from an order to its level, so a cancel goes ID → `Order` → `Level` in O(1) (guide 5.6).
- No part of the book calls `malloc` after startup. Orders and levels come from pools, index nodes come from the recycling buffers, and events go into a preallocated array (guide 3, 10).

---

## 3. Activity diagrams: processing one request

What happens from the moment the engine takes an `InboundOrder` until it returns the events. The function name is shown in each box, so you can follow along in `order_book.h`. The flow is split in two to keep each diagram readable:
- **3a** routes the request and handles add, cancel and modify,
- **3b** is the shared lifecycle every order that can trade goes through, including matching.

### 3a. Routing add, cancel and modify

```mermaid
flowchart TD
    START(("start")) --> ROUTE{"MatchingEngine::process_order()<br/>is there a book for this symbol?"}
    ROUTE -- "no" --> REJ_SYM["emit OrderRejected<br/>UNKNOWN_SYMBOL"]
    ROUTE -- "yes" --> RESET["reset_events()<br/>event count = 0"]
    RESET --> ACTION{"action?"}

    ACTION -- "ADD" --> VALIDATE{"validate_new_order()<br/>valid?"}
    VALIDATE -- "no" --> REJ_A["emit OrderRejected<br/>(reason code)"]
    VALIDATE -- "yes" --> ALLOC{"order_pool_.allocate()<br/>slot free?"}
    ALLOC -- "no" --> REJ_POOL["emit OrderRejected<br/>ORDER_POOL_EXHAUSTED"]
    ALLOC -- "yes" --> BUILD["construct_at(Order)<br/>prepare_visible_slice()<br/>orders_[id] = NEW"]
    BUILD --> EIO

    ACTION -- "CANCEL" --> FIND_C{"find_active_order()<br/>found?"}
    FIND_C -- "no" --> REJ_C["emit OrderRejected<br/>NOT_FOUND / NOT_ACTIVE"]
    FIND_C -- "yes" --> CANCEL["emit OrderCancelled<br/>retire_order(CANCELLED)"]

    ACTION -- "MODIFY" --> FIND_M{"find_active_order()<br/>found?"}
    FIND_M -- "no" --> REJ_C
    FIND_M -- "yes" --> CHECK_M{"stop order, quantity 0,<br/>price ≤ 0, or post-only<br/>that would now trade?"}
    CHECK_M -- "yes" --> REJ_M["emit OrderRejected"]
    CHECK_M -- "no" --> KIND{"what changed?"}
    KIND -- "same price,<br/>smaller quantity" --> REDUCE["reduce_order_quantity()<br/>keeps time priority<br/>emit OrderReduced"]
    KIND -- "nothing" --> NOOP["no change"]
    KIND -- "new price or<br/>larger quantity" --> REPLACE["emit OrderCancelled<br/>retire_order(old)<br/>loses time priority"]
    REPLACE --> ALLOC_M{"allocate replacement<br/>slot free?"}
    ALLOC_M -- "no" --> REJ_POOL
    ALLOC_M -- "yes" --> BUILD_M["construct_at(Order)<br/>same id, new price / qty"]
    BUILD_M --> EIO

    EIO[["execute_inbound_order()<br/>see diagram 3b"]]
    STOPCHK{"trigger_stop_orders()<br/>is a stop ready?"}
    FIRE[["activate_stop_order()<br/>STOP → MARKET<br/>STOP_LIMIT → LIMIT<br/>see diagram 3b"]]

    REJ_SYM --> DONE
    REJ_A --> DONE
    REJ_POOL --> DONE
    REJ_C --> DONE
    REJ_M --> DONE
    CANCEL --> DONE
    REDUCE --> DONE
    NOOP --> DONE
    EIO --> STOPCHK
    STOPCHK -- "yes: fire one,<br/>then look again" --> FIRE
    FIRE --> STOPCHK
    STOPCHK -- "no" --> DONE
    DONE["return events()<br/>std::span&lt;const Event&gt;"] --> STOP(("end"))
```

### 3b. Shared lifecycle and matching: `execute_inbound_order()`

Used by new orders, modify replacements and triggered stop orders.

```mermaid
flowchart TD
    IN(("order in")) --> ACCEPT["emit OrderAccepted<br/>(skipped for a triggered stop)"]
    ACCEPT --> ISSTOP{"stop order?"}
    ISSTOP -- "yes" --> PARK["park_stop_order()<br/>wait in stop map"]
    ISSTOP -- "no" --> MATCH

    subgraph MATCHING["match()"]
        MATCH{"best opposite level<br/>marketable?"}
        MATCH -- "yes" --> LEVEL["next level, best → worst<br/>(skip nullptr levels)"]
        LEVEL --> FIFO{"aggressor has qty<br/>and level not empty?"}
        FIFO -- "yes: oldest order" --> TRADE["execute_trade_slice()<br/>trade at passive price<br/>emit Trade + passive fill"]
        TRADE --> PDONE{"passive fully filled?"}
        PDONE -- "yes" --> PRETIRE["retire_order(passive, FILLED)"]
        PDONE -- "no" --> HIDDEN{"visible part used up,<br/>hidden qty left?"}
        HIDDEN -- "yes" --> ICE["replenish_iceberg()<br/>move to back of queue"]
        HIDDEN -- "no" --> FIFO
        ICE --> FIFO
        PRETIRE --> FIFO
        FIFO -- "no" --> MORE{"aggressor has qty and<br/>next level marketable?"}
        MORE -- "yes" --> LEVEL
        MORE -- "no: sweep finished" --> REFRESH["refresh_best_level()<br/>once, after the sweep"]
    end

    MATCH -- "no" --> FILLED
    REFRESH --> FILLED
    FILLED{"aggressor<br/>fully filled?"}
    FILLED -- "yes" --> RFILL["emit aggressor fill<br/>retire_order(FILLED)"]
    FILLED -- "no" --> RESTOK{"allows_resting()?<br/>LIMIT, GTC, ICEBERG,<br/>POST_ONLY, STOP_LIMIT"}
    RESTOK -- "yes" --> REST["insert_order() into its level<br/>update best price<br/>emit OrderRested<br/>(no free level: cancel instead)"]
    RESTOK -- "no: MARKET,<br/>IOC, FOK" --> KILL["emit OrderCancelled<br/>for the remainder<br/>retire_order(CANCELLED)"]

    PARK --> OUT
    RFILL --> OUT
    REST --> OUT
    KILL --> OUT
    OUT(("back to 3a"))
```

**How to read them**
- **Diamonds** are decisions, **rectangles** are actions, and the inner box in 3b is the matching loop (guide 12.2).
- Every path in 3a ends at the same place: `return events()`. The caller gets every event this request produced, in order (guide 11.1).
- **Rejections never change the book.** Every reject branch exits before anything is allocated or inserted.
- **Three entry points, one lifecycle:** a new order, a modify's replacement and a triggered stop all enter 3b (guide 12.1). The loop at the end of 3a is the **stop cascade** (guide 12.7): each triggered stop goes through the same lifecycle and can trade, which can make more stops ready.
- `refresh_best_level()` runs **once, after the whole sweep**, not after each level (guide 12.6), so the map of levels is rescanned once instead of once per level.
- `trigger_stop_orders()` runs in 3a, only after 3b is **completely done** (guide 12.7). The incoming order takes every level it can reach and rests its remainder before any stop gets to trade.
