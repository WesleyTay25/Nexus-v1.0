# Order Book Matching Engine: UML Diagrams

Visual companion to the [Architectural Decision Guide](Order%20Book%20Matching%20Engine%20-%20Architectural%20Decision%20Guide.md). The guide explains **why** each decision was made; these diagrams show **how the pieces fit together** and **how a request flows through them**.

The diagrams are written in [Mermaid](https://mermaid.js.org/), so GitHub renders them directly. In VS Code, install a Mermaid preview extension to see them.

**Status:** the matching engine (sections 2 and 3) and the multi-worker pipeline (section 4) are built. Components drawn with a **dashed border** are planned for later parts and don't exist yet.

---

## 1. Component diagram: the whole system

Who talks to whom, and which thread each part runs on.

```mermaid
flowchart LR
    subgraph CLIENTS["Clients"]
        TERM["terminal"]
        BOT["liquidity bot"]
    end

    subgraph NET["Network thread (Part 2)"]
        GW["Gateway + Sessions<br/>TCP, binary protocol"]
    end

    subgraph PIPE["Pipeline (details in section 4)"]
        DISP["Dispatcher<br/>on the thread that calls dispatch()"]
        subgraph LANE0["Worker thread 0"]
            ME0["Worker + MatchingEngine<br/>one OrderBook per symbol"]
        end
        subgraph LANEN["Worker thread N"]
            MEN["Worker + MatchingEngine<br/>one OrderBook per symbol"]
        end
        subgraph AGGT["Aggregator thread"]
            AGG["Aggregator<br/>global sequence numbers"]
        end
    end

    subgraph OUT["Output threads (later parts)"]
        MD["Market data<br/>publisher"]
        JR["Journal<br/>(event log, replay)"]
        ACK["Client acks<br/>and fills"]
    end

    TERM -- "orders over TCP" --> GW
    BOT -- "orders over TCP" --> GW
    GW -- "dispatch(order, due_time)" --> DISP
    DISP -- "SPSCQueue&lt;InboundMessage&gt;" --> ME0
    DISP -- "SPSCQueue&lt;InboundMessage&gt;" --> MEN
    ME0 -- "SPSCQueue&lt;OutboundMessage&gt;" --> AGG
    MEN -- "SPSCQueue&lt;OutboundMessage&gt;" --> AGG
    AGG -- "Output" --> MD
    AGG -- "Output" --> JR
    AGG -- "Output" --> ACK
    ACK -. "TCP replies" .-> GW

    classDef planned stroke-dasharray: 6 4
    class TERM,BOT,GW,MD,JR,ACK planned
```

**How to read it**

| Component | File | Role |
|---|---|---|
| Gateway + Sessions | *Part 2* | accepts TCP connections, decodes binary messages into `InboundOrder` |
| `Dispatcher` | `pipeline/dispatcher.h` | numbers every order and sends it to the worker that owns its symbol |
| `Worker` | `pipeline/worker.h` | runs its own `MatchingEngine` on its own thread |
| `Aggregator` | `pipeline/aggregator.h` | merges the events of all workers and gives out global sequence numbers |
| `SPSCQueue` | `core/spsc_queue.h` | carries messages between two threads with no locks (guide 4) |
| `MatchingEngine` | `matching/matching_engine.h` | looks up the book for the request's symbol and calls add / cancel / modify (guide 13) |
| `OrderBook` | `matching/order_book.h` | one per symbol; owns every order, level and index for that symbol (guide 9–12) |
| Market data / Journal / Acks | *later parts* | publish prices, write the event log for replay (guide 8.1), tell clients what happened |

- **Each worker thread owns its own order books.** Nothing else touches a book, so the books need no locks (guide 3.9).
- Data crosses threads **only through SPSC queues**, as copied, trivially copyable structs (`InboundMessage`, `OutboundMessage`), never as pointers.
- There is no gateway yet, so for now only the tests and the benchmark call `dispatch()`.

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
        MATCH -- "yes" --> LEVEL["best level left<br/>(first entry in the map)"]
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

---

## 4. The multi-worker pipeline (`src/pipeline/`)

The matching engine from sections 2 and 3 handles one order at a time on one thread. The pipeline runs **several engines at once, each on its own thread with its own symbols**, and merges their results back into one numbered stream.

| Diagram | Question it answers |
|---|---|
| 4.1 | Which thread runs what, and what crosses between threads? |
| 4.2 | Which classes are there, and who owns whom? |
| 4.3 | What exactly is each class responsible for? |
| 4.4 | What is inside the messages, and what are the three numbers for? |
| 4.5 | What happens at startup? |
| 4.6 | What happens to one order, from start to finish? |
| 4.7 | What loop does each thread run? |
| 4.8 | How does everything shut down without losing an order? |
| 4.9 | What order do the results come out in? |
| 4.10 | What happens when one stage is too slow? |

### 4.1 Threads and queues

Drawn with 2 workers. With `N` workers there are **N + 2 threads**.

```mermaid
flowchart LR
    CALLER["Caller<br/>the tests now, later the<br/>benchmark and the gateway"]

    subgraph T1["Caller's thread"]
        DISP["Dispatcher<br/>numbers the order,<br/>picks the worker"]
        ROUTER["SymbolRouter<br/>symbol → worker"]
    end

    IN0[["inbound queue 0<br/>SPSCQueue&lt;InboundMessage&gt;"]]
    IN1[["inbound queue 1<br/>SPSCQueue&lt;InboundMessage&gt;"]]

    subgraph T2["Worker thread 0"]
        W0["Worker 0"]
        E0["MatchingEngine<br/>books: AAPL, NVDA"]
    end

    subgraph T3["Worker thread 1"]
        W1["Worker 1"]
        E1["MatchingEngine<br/>books: MSFT, TSLA"]
    end

    OUT0[["outbound queue 0<br/>SPSCQueue&lt;OutboundMessage&gt;"]]
    OUT1[["outbound queue 1<br/>SPSCQueue&lt;OutboundMessage&gt;"]]

    subgraph T4["Aggregator thread"]
        AGG["Aggregator<br/>merges the streams, gives out<br/>global sequence numbers"]
        OUTPUT["Output<br/>supplied by the caller"]
    end

    CALLER -- "dispatch(order, due_time)" --> DISP
    DISP -- "worker_of(symbol)" --> ROUTER
    DISP -- "push" --> IN0
    DISP -- "push" --> IN1
    IN0 -- "pop" --> W0
    IN1 -- "pop" --> W1
    W0 -- "process_order()" --> E0
    W1 -- "process_order()" --> E1
    W0 -- "push" --> OUT0
    W1 -- "push" --> OUT1
    OUT0 -- "pop" --> AGG
    OUT1 -- "pop" --> AGG
    AGG -- "event() · order_done()" --> OUTPUT
```

**How to read it**
- Each large box is **one thread**. The queues sit outside the boxes because they are not threads: they are memory shared by the two threads next to them.
- **Every queue has exactly one pushing thread and one popping thread.** That is what makes a single-producer, single-consumer queue enough (guide 4.1).

| Queue | Only this thread pushes | Only this thread pops |
|---|---|---|
| inbound `i` | the caller's thread (dispatcher) | worker thread `i` |
| outbound `i` | worker thread `i` | the aggregator thread |

- **There are no locks.** While the pipeline runs, the queues are the only things two threads change together. Everything else that changes belongs to a single thread.
- The dispatcher has **no thread of its own**. It runs on whichever thread calls `dispatch()`.

### 4.2 Class diagram

```mermaid
classDiagram
    direction TB

    class Pipeline~Engine, Output, InboundCapacity, OutboundCapacity~ {
        -SymbolRouter router_
        -array~unique_ptr~Lane~~ lanes_
        -Dispatcher dispatcher_
        -Aggregator aggregator_
        -thread aggregator_thread_
        -bool stopped_
        +Pipeline(symbols, worker_count, output)
        +dispatch(order, due_time) void
        +stop() void
        +last_global_sequence() SequenceNumber
        +dispatcher_waits() uint64
        +worker_waits(worker) uint64
    }

    class Lane {
        +Engine engine
        +InboundQueue inbound
        +OutboundQueue outbound
        +Worker worker
        +thread thread
    }

    class SymbolRouter {
        -unordered_map workers_
        -size_t worker_count_
        +worker_of(symbol) size_t
        +worker_count() size_t
    }

    class WorkerQueues~Queue~ {
        -array~Queue*~ queues_
        -size_t count_
        +add(queue) void
        +operator[](worker) Queue
        +size() size_t
    }

    class Dispatcher~Queue~ {
        -SymbolRouter router_
        -WorkerQueues queues_
        -MessageNumber message_number_
        -uint64 full_queue_waits_
        +dispatch(order, due_time) void
        +stop() void
        +full_queue_waits() uint64
        -push(queue, message) void
    }

    class Worker~Engine, InboundQueue, OutboundQueue~ {
        -Engine& engine_
        -InboundQueue& inbound_
        -OutboundQueue& outbound_
        -uint64 full_queue_waits_
        +run() void
        +full_queue_waits() uint64
        -send_events(message, events) void
        -push(message) void
    }

    class Aggregator~Queue, Output~ {
        -WorkerQueues queues_
        -Output& output_
        -SequenceNumber global_sequence_
        +run() void
        +last_global_sequence() SequenceNumber
        -take_order(queue, message) void
    }

    class SPSCQueue~T, N~ {
        -array~T~ buffer_
        -Cursor head_
        -Cursor tail_
        +push(value) bool
        +pop(value) bool
    }

    class MatchingEngine {
        -map books_
        +prepare_symbol(symbols) void
        +process_order(order) span~const Event~
    }

    class OrderBook {
        +add_order() span~const Event~
        +cancel_order() span~const Event~
        +modify_order() span~const Event~
    }

    class Output {
        <<supplied by the caller>>
        +event(message, global_sequence) void
        +order_done(message) void
    }

    Pipeline *-- "1..16" Lane : owns
    Pipeline *-- "1" SymbolRouter : owns
    Pipeline *-- "1" Dispatcher : owns
    Pipeline *-- "1" Aggregator : owns
    Lane *-- "1" MatchingEngine : owns
    Lane *-- "2" SPSCQueue : owns
    Lane *-- "1" Worker : owns
    MatchingEngine *-- "1..*" OrderBook : owns
    Dispatcher *-- "1" SymbolRouter : own copy
    Dispatcher *-- "1" WorkerQueues : inbound list
    Aggregator *-- "1" WorkerQueues : outbound list
    WorkerQueues o-- "1..16" SPSCQueue : points to
    Worker --> MatchingEngine : uses
    Worker --> SPSCQueue : uses
    Aggregator --> Output : calls
```

**How to read it**
- **Filled diamond:** owns. The part lives inside the owner and is destroyed with it.
- **Hollow diamond:** points to, but does not own.
- **Plain arrow:** holds a reference and uses it.
- `Pipeline` owns everything except `Output`. The dispatcher, workers and aggregator only refer to queues and engines that live in a `Lane`, so each stage can also be built and tested alone.
- `Output` is not a class in the code. It means "any type with these two functions", checked by the compiler because it is a template parameter. There is no virtual call (guide 5.4).

### 4.3 What each class is responsible for

| Class | In one sentence | Runs on |
|---|---|---|
| `Pipeline` | Builds all parts, starts the threads, shuts them down in the right order | caller's thread |
| `Lane` | Keeps everything that belongs to one worker together | nothing runs in it, it only holds data |
| `SymbolRouter` | Decides which worker owns a symbol | caller's thread |
| `WorkerQueues` | A short list with one queue per worker | caller's thread and aggregator thread, one list each |
| `Dispatcher` | Numbers every order and sends it to the right worker | caller's thread |
| `Worker` | Matches the orders of its own symbols and passes on the events | its own worker thread |
| `Aggregator` | Merges all workers' events into one numbered stream | aggregator thread |
| `SPSCQueue` | Hands messages from one thread to one other thread | one thread at each end |
| `MatchingEngine` | Finds the order book for a symbol and runs the request | its worker's thread |
| `Output` | Decides what to do with the results | aggregator thread |

#### `Pipeline` (`pipeline/pipeline.h`)
- **Responsible for**
  - checking that the number of workers is between 1 and 16
  - allocating all the pipeline's memory at startup: engines, books, queues
  - preparing each symbol's book in the engine of the worker that owns it
  - starting one thread per worker and one for the aggregator, and asking macOS for fast cores
  - stopping: every order already sent is finished before `stop()` returns. The destructor calls `stop()` too
- **Not responsible for:** numbering, routing, matching or merging. It passes `dispatch()` straight to the `Dispatcher`.
- **Owns:** the router, all lanes, the dispatcher, the aggregator and the aggregator's thread.
- **Rules for the caller**
  - only the thread that created the pipeline may call `dispatch()` and `stop()`
  - `last_global_sequence()`, `dispatcher_waits()` and `worker_waits()` may only be read after `stop()`, because the threads write them without locks. The two wait counters may also be read while the pipeline is empty, because no thread is writing then
  - the `Output` must live longer than the pipeline

#### `Lane` (a struct inside `Pipeline`)
- **Responsible for:** holding one worker's engine, two queues, `Worker` object and thread, so they are created and destroyed together.
- **Not responsible for:** any logic. It has no functions.
- **Why its queues are not private to its thread:** the lane *stores* them, but the dispatcher pushes into `inbound` and the aggregator pops from `outbound`.

#### `SymbolRouter` (`pipeline/symbol_router.h`)
- **Responsible for**
  - dealing the symbols out like cards at startup: first to worker 0, second to worker 1, and so on
  - answering `worker_of(symbol)`, always with the same answer. A book lives inside one worker, so its symbol can never move
  - sending unknown symbols to worker 0, whose engine rejects them. The sender still gets an answer
- **Not responsible for:** pushing anything, or balancing the load. If one symbol is very busy, its worker is very busy.
- **Owns:** a hash table that is filled once at startup and never changed.

#### `WorkerQueues` (`pipeline/worker_queues.h`)
- **Responsible for:** keeping up to 16 queue pointers in worker order, in a fixed array that never touches the heap.
- **Not responsible for:** the queues themselves. It does not own them, and they must outlive it.
- **Used twice:** the dispatcher has a list of all inbound queues, the aggregator has a list of all outbound queues.

#### `Dispatcher` (`pipeline/dispatcher.h`)
- **Responsible for**
  - giving every order a **message number**: 1, 2, 3, ... across all symbols
  - attaching the `due_time` to the order
  - asking the router for the worker and pushing the message into that worker's queue
  - waiting when the queue is full. It never drops an order
  - sending one stop message to every worker at the end
  - counting how many messages found their queue full
- **Not responsible for:** checking whether an order is valid (the engine does that), or deciding the `due_time` (the caller does).
- **Must be:** the only one pushing into the inbound queues.

#### `Worker` (`pipeline/worker.h`)
- **Responsible for**
  - taking orders from its inbound queue, one at a time and in order
  - running each one through its own engine
  - **copying** every event into its outbound queue. The engine's event buffer is overwritten by the next order, so a pointer into it would not be safe
  - marking the last event of each order, or sending `NO_EVENTS` if there were none
  - waiting when the outbound queue is full. It never drops an event
  - sending `WORKER_FINISHED` when it receives the stop message, then returning
- **Not responsible for:** matching rules (that is the engine), global numbering (that is the aggregator), or creating its engine and queues (that is the pipeline).
- **Must be:** the only one using its engine. That is why the engine needs no locks.

#### `Aggregator` (`pipeline/aggregator.h`)
- **Responsible for**
  - visiting the workers in turn and taking **one whole order** from each, so a busy worker can't make the others wait forever
  - keeping the events of one order together in the output
  - giving every event a **global sequence number** with no gaps
  - calling `output.event()` for every event and `output.order_done()` once per order
  - returning once every worker has sent `WORKER_FINISHED`
- **Not responsible for:** putting orders of different workers back into their input order (see 4.9), or measuring latency (the `Output` does).
- **Must be:** the only one popping from the outbound queues.

#### `SPSCQueue` (`core/spsc_queue.h`)
- **Responsible for**
  - handing copies of messages from one thread to another, in order. A message only becomes visible once it has been written completely (guide 4.5)
  - keeping a copy of the other side's cursor on each side, so the real one is only read when the queue looks full or empty (guide 4.10)
- **Not responsible for:** waiting. `push()` returns `false` when full and `pop()` returns `false` when empty. The dispatcher, worker and aggregator decide to wait.

#### `MatchingEngine` and `OrderBook` (`matching/`)
- **Responsible for:** the trading rules, and the per-book sequence numbers. See sections 2 and 3.
- **Not responsible for:** anything about threads. They don't know that the pipeline exists, so the same engine also runs alone as the single-threaded baseline.

#### `Output` (written by whoever uses the pipeline)
- **Responsible for**
  - `event(message, global_sequence)`: what to do with an event, for example store it, publish it or count it
  - `order_done(message)`: what to do when an order is complete. The latency benchmark reads the clock here
- **Keep it fast:** it runs on the aggregator's thread, so a slow `Output` slows down the whole pipeline.

### 4.4 The messages and the three numbers

```mermaid
classDiagram
    direction LR

    class InboundOrder {
        +RequestAction action
        +Symbol symbol
        +OrderId order_id
        +Side side
        +Price price
        +Quantity quantity
        +...
    }

    class InboundMessage {
        +InboundOrder order
        +MessageNumber message_number
        +TimeStamp due_time
        +bool stop
    }

    class Event {
        +EventType type
        +PayLoad payload
    }

    class OutboundMessage {
        +Event event
        +Symbol symbol
        +MessageNumber message_number
        +TimeStamp due_time
        +OutboundKind kind
    }

    class OutboundKind {
        <<enumeration>>
        EVENT
        LAST_EVENT
        NO_EVENTS
        WORKER_FINISHED
    }

    InboundMessage *-- "1" InboundOrder
    OutboundMessage *-- "1" Event
    OutboundMessage --> OutboundKind
    InboundMessage ..> OutboundMessage : the worker copies symbol, number and due time
```

**Why `OutboundKind` exists:** one order can cause thousands of events or none at all, so the aggregator can't know by itself when an order is complete.

| Kind | Meaning | What the aggregator does |
|---|---|---|
| `EVENT` | more events of this order follow | `event()`, then waits for the rest of the order |
| `LAST_EVENT` | the last event of this order | `event()`, then `order_done()` |
| `NO_EVENTS` | done, but nothing happened (for example a modify that changes nothing) | only `order_done()` |
| `WORKER_FINISHED` | this worker has stopped | one worker less to wait for |

**Three different numbers, easy to mix up:**

| Number | Given by | Counts | Tells you |
|---|---|---|---|
| message number | `Dispatcher` | orders, across all symbols | the order in which requests came **in** |
| book sequence number (inside the event) | `OrderBook` | events of one symbol | the exact history of one book |
| global sequence number | `Aggregator` | events, across all symbols | the order in which results came **out** |

`due_time` is not a sequence number. It is the time an order **should** have been sent, chosen by the caller. It travels along unchanged, so `latency = time in order_done() − due_time`.

### 4.5 Startup

Everything here happens in the constructor of `Pipeline`, before the first order. This is the only place where the pipeline allocates memory.

```mermaid
sequenceDiagram
    autonumber
    participant C as Caller
    participant P as Pipeline
    participant R as SymbolRouter
    participant L as Lanes
    participant A as Aggregator thread
    participant W as Worker threads

    C->>P: Pipeline(symbols, worker_count, output)
    P->>P: checked(worker_count), abort unless 1 to 16
    P->>R: create, deal the symbols out to the workers
    loop for every worker
        P->>L: allocate a lane (engine, two queues, worker)
    end
    loop for every symbol
        P->>R: worker_of(symbol)
        R-->>P: worker number
        P->>L: engine.prepare_symbol(symbol), reserves the whole book
    end
    P->>P: create the dispatcher with all inbound queues
    P->>P: create the aggregator with all outbound queues
    P->>A: start the thread
    activate A
    A->>A: prefer_fast_core(), then run()
    P->>W: start one thread per lane
    activate W
    W->>W: prefer_fast_core(), then run()
    P-->>C: ready for dispatch()
    Note over A,W: both keep checking their empty queues (spinning) until orders arrive
    deactivate W
    deactivate A
```

The router is created **first**, because it decides both where a book is created and where its orders are sent. The dispatcher gets a copy of that same router, so an order always arrives at the worker that has its book.

### 4.6 The life of one order

A buy order for MSFT that trades with one resting sell order. MSFT belongs to worker 1.

```mermaid
sequenceDiagram
    autonumber
    participant C as Caller
    participant D as Dispatcher
    participant IQ as Inbound queue 1
    participant W as Worker 1
    participant E as MatchingEngine 1
    participant OQ as Outbound queue 1
    participant A as Aggregator
    participant O as Output

    rect rgba(100, 150, 255, 0.12)
        Note over C,D: caller's thread
        C->>D: dispatch(order, due_time)
        D->>D: worker_of(MSFT) = 1, message number = 57
        D->>IQ: push(order, 57, due_time)
        D-->>C: return, the next order can be sent already
    end

    rect rgba(100, 200, 120, 0.12)
        Note over W,E: worker thread 1
        W->>IQ: pop()
        IQ-->>W: message 57
        W->>E: process_order(order)
        E-->>W: span of 4 events
        W->>OQ: push(accepted, EVENT)
        W->>OQ: push(trade, EVENT)
        W->>OQ: push(resting order filled, EVENT)
        W->>OQ: push(incoming order filled, LAST_EVENT)
    end

    rect rgba(255, 170, 80, 0.12)
        Note over A,O: aggregator thread
        loop until LAST_EVENT
            A->>OQ: pop()
            OQ-->>A: next event of message 57
            A->>O: event(message, next global sequence number)
        end
        A->>O: order_done(message)
        Note over O: latency = now − due_time
    end
```

**How to read it**
- Each coloured block is **one thread**. The blocks are drawn one below the other, but in reality they overlap: while worker 1 matches order 57, the caller is already dispatching order 58, and the aggregator can already be reading the first event of 57.
- That overlap is where the speed comes from. A **single** order does not get faster. It has to pass through two queues, so on its own it takes a little longer than in the bare engine.

### 4.7 The loop of each thread

**Dispatcher: `dispatch()`, once per order on the caller's thread**

```mermaid
flowchart TD
    S(("dispatch(order,<br/>due_time)")) --> N["message number + 1"]
    N --> R["router_.worker_of(symbol)"]
    R --> P{"push into that<br/>worker's queue:<br/>room?"}
    P -- "yes" --> E(("return"))
    P -- "no" --> C["full_queue_waits + 1<br/>(once per message)"]
    C --> SP["spin_pause()"]
    SP --> P2{"try again:<br/>room?"}
    P2 -- "no" --> SP
    P2 -- "yes" --> E
```

**Worker: `run()`, one per worker thread**

```mermaid
flowchart TD
    S(("run()")) --> POP{"inbound_.pop():<br/>message there?"}
    POP -- "no" --> SP["spin_pause()"]
    SP --> POP
    POP -- "yes" --> STOP{"stop message?"}
    STOP -- "yes" --> FIN["push WORKER_FINISHED"]
    FIN --> E(("return,<br/>thread ends"))
    STOP -- "no" --> ENG["engine_.process_order(order)<br/>see section 3"]
    ENG --> ANY{"any events?"}
    ANY -- "no" --> NOEV["push NO_EVENTS"]
    NOEV --> POP
    ANY -- "yes" --> COPY["copy the next event into the message"]
    COPY --> LAST{"last one of<br/>this order?"}
    LAST -- "no" --> PE["push EVENT"]
    PE --> COPY
    LAST -- "yes" --> PL["push LAST_EVENT"]
    PL --> POP
```

Every push in this diagram waits if the outbound queue is full, in the same way as the dispatcher.

**Aggregator: `run()`, on the aggregator thread**

```mermaid
flowchart TD
    S(("run()")) --> INIT["running = number of workers"]
    INIT --> RUN{"running > 0?"}
    RUN -- "no" --> E(("return,<br/>thread ends"))
    RUN -- "yes" --> NEXT{"another worker left<br/>in this round?"}
    NEXT -- "no" --> IDLE["spin_pause() if every<br/>queue was empty"]
    IDLE --> RUN
    NEXT -- "yes" --> POP{"pop from its queue:<br/>message there?"}
    POP -- "no" --> NEXT
    POP -- "yes" --> FIN{"WORKER_FINISHED?"}
    FIN -- "yes" --> DEC["running − 1"]
    DEC --> NEXT

    FIN -- "no" --> TAKE[["take_order()<br/>one whole order,<br/>see below"]]
    TAKE --> NEXT
```

**Aggregator: `take_order()`, starting with the message that was just popped**

```mermaid
flowchart TD
    S(("first message<br/>of an order")) --> KIND{"kind?"}
    KIND -- "NO_EVENTS" --> DONE["output_.order_done()"]
    KIND -- "EVENT" --> OUT["global sequence + 1<br/>output_.event()"]
    OUT --> WAIT["pop the next message from the same<br/>queue, spin until it is there"]
    WAIT --> KIND
    KIND -- "LAST_EVENT" --> OUT2["global sequence + 1<br/>output_.event()"]
    OUT2 --> DONE
    DONE --> E(("back to run()"))
```

The aggregator **stays with one queue** until the order is complete. That can't block forever: the worker has already matched the order and only has to finish copying its events.

### 4.8 Shutdown

```mermaid
sequenceDiagram
    autonumber
    participant C as Caller
    participant P as Pipeline
    participant D as Dispatcher
    participant W as Every worker
    participant A as Aggregator

    C->>P: stop() (or the destructor calls it)
    P->>D: stop()
    D->>W: stop message, behind the last order in each queue
    P->>P: wait for the worker threads (join)
    W->>W: finish all orders still in the queue
    W->>A: remaining events
    W->>A: WORKER_FINISHED
    W-->>P: worker threads end
    P->>P: wait for the aggregator thread (join)
    A->>A: handle everything still in the queues
    A-->>P: thread ends after the last WORKER_FINISHED
    P-->>C: return, the results can be read now
```

**Why nothing gets lost**
- The stop message uses the **same queue** as the orders, so a worker only sees it after every order in front of it.
- `WORKER_FINISHED` works the same way: the aggregator only sees it after all of that worker's events.
- The threads are joined in the direction of the flow, workers first and then the aggregator. The aggregator keeps emptying the outbound queues in the meantime, so a worker can never get stuck on a full one.

### 4.9 What order the results come out in

| | Guaranteed? | Why |
|---|---|---|
| Orders of the **same symbol** keep their order | ✅ yes | one symbol, one worker, one queue |
| Orders of symbols on the **same worker** keep their order | ✅ yes | same queue |
| The events of **one order** stay together | ✅ yes | the aggregator takes whole orders |
| Global sequence numbers have **no gaps** | ✅ yes | only the aggregator gives them out |
| Orders on **different workers** keep their input order | ❌ no | one worker may finish earlier than another |
| The global sequence is **the same in every run** | ❌ no, except with 1 worker | it depends on the timing of the threads |

**Example with 2 workers:** order 1 is a large AAPL order (worker 0), order 2 is a small MSFT order (worker 1). Worker 1 may finish first, so order 2 can come out with the lower global sequence numbers. Both books are still exactly right, because the two symbols never affect each other. The original order can be found again through the message number.

### 4.10 When one stage is too slow

The queues have a fixed size (1,024 messages by default) and nothing is ever dropped. So a slow stage makes the stage **before** it wait (**backpressure**):

```mermaid
flowchart RL
    O["slow Output or<br/>aggregator"] -- "outbound queues fill up" --> W["workers wait<br/>worker_waits(i) goes up"]
    W -- "inbound queues fill up" --> D["dispatcher waits<br/>dispatcher_waits() goes up"]
    D -- "dispatch() takes longer" --> C["the caller falls behind,<br/>latency goes up<br/>because of due_time"]
```

The two counters show where the slow stage is:

| `worker_waits` | `dispatcher_waits` | The slowest stage is probably |
|---|---|---|
| low | low | the caller: the pipeline can keep up |
| low | high | the workers |
| high | high | the aggregator or the `Output` |

**Waiting means spinning.** A waiting thread keeps checking instead of sleeping, because waking a sleeping thread takes microseconds. The price is that every pipeline thread keeps a core busy even when there are no orders, so the number of workers is limited by the number of fast cores.

**Avoiding false sharing:** the dispatcher and the aggregator update their own counters for every order, on different threads. `alignas(128)` puts them on separate cache lines inside `Pipeline`, just like the two cursors inside each `SPSCQueue` (guide 4.3).
