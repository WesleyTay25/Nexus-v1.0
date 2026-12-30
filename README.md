# Nexus

A limit order book and matching engine in C++20, with a pipeline that spreads symbols over several threads, and a benchmark that shows when that helps and when it doesn't.

- **45 ns** for a typical order on one thread, p99 125 ns, in a simulated market where 95% of orders are cancelled
- **19.2 million orders per second** with 4 workers, 2.65x a single thread, when the load is spread evenly over 8 symbols
- **No heap allocations and no locks** once trading has started
- Checked against a separate, deliberately simple order book: every event has to be identical

Measured on an Apple M4 Pro. [Full results below](#results), including where the pipeline loses.

## What it does

- **Price-time priority** with one book per symbol
- **Order types:** limit, market, immediate-or-cancel, fill-or-kill, good-till-cancelled, stop, stop-limit, iceberg and post-only
- **Actions:** add, cancel and modify. Making an order smaller keeps its place in the queue, a new price or a larger size loses it
- **Events:** every change is reported as a numbered event (accepted, rested, trade, filled, cancelled and so on)

## How it works

```mermaid
flowchart LR
    C["<b>dispatcher</b><br/>numbers each order"]
    C -- "SPSC queue" --> W1["<b>worker 1</b><br/>own engine<br/>AAPL, NVDA"]
    C -- "SPSC queue" --> W2["<b>worker 2</b><br/>own engine<br/>MSFT, TSLA"]
    W1 -- "SPSC queue" --> A["<b>aggregator</b><br/>one global sequence"]
    W2 -- "SPSC queue" --> A
    A --> O["your output"]
```

- **A book belongs to one thread.** Each symbol is assigned to a worker at startup and never moves, so the engine itself needs no locks.
- **Threads only talk through queues.** Each queue has a single producer and a single consumer (SPSC). If one is full, the sender waits. Orders are never dropped.
- **Orders of the same symbol stay in order.** Orders of different symbols may overtake each other. The aggregator then gives every event one global sequence number.
- **Memory is reserved at startup.** Orders come from a fixed pool, and the maps reuse their freed nodes. A test counts heap allocations while 100,000 orders go through, and expects zero.

The engine also works on its own, without the pipeline.

## Results

Everything was measured on an Apple M4 Pro. Here is the [full benchmark report](docs/official-2026-12-31-0326.txt).

### The engine on one thread

| Simulated order flow | Orders per second | Typical | p99 | p99.9 |
|---|---|---|---|---|
| `market`: 95% of orders cancelled | 22.2 M | 45 ns | 125 ns | 208 ns |
| `mixed`: 14% of messages trade | 19.0 M | 52 ns | 167 ns | 250 ns |

The time for one cancel and one add depends on the size of the book:

| Live orders | 1,000 | 10,000 | 100,000 | 300,000 |
|---|---|---|---|---|
| Time | 48 ns | 51 ns | 76 ns | 194 ns |

Most of that growth is probably the cost of reaching memory. A large book no longer fits in the cache, and on this machine main memory takes 122 ns against 7 ns for the L2 cache.

### Pipeline: throughput

Orders are sent as fast as possible, in million orders per second. "Bare engine" is one thread without any queues.

![Bar chart of the maximum throughput with the bare engine and with 1, 2 and 4 workers. Four workers win clearly with 8 equally busy symbols, win by less when one symbol gets half of the orders, and lose clearly with 1 symbol. The table below has the numbers.](docs/throughput.png)

| Input | Bare engine | 1 worker | 2 workers | 4 workers |
|---|---|---|---|---|
| 8 symbols, equally busy | 7.3 | 5.2 (0.71x) | 10.2 (1.41x) | **19.2 (2.65x)** |
| 8 symbols, one gets half of all orders | 8.6 | 6.0 (0.69x) | 9.6 (1.11x) | 12.6 (1.45x) |
| 1 symbol | 20.2 | 9.9 (0.49x) | 9.9 (0.49x) | 8.2 (0.41x) |

- **Workers only help if the load is spread out.** A symbol can't be split, so with one symbol the extra threads only add work.
- **4 workers could still be faster.** One worker's share takes the bare engine 58 ns per order, so four of them could in theory reach about 15 ns. The pipeline takes 52 ns. Most of the difference is probably the cost of passing messages between threads.
- **Part of the gain isn't parallel work.** With 4 workers each engine has 2 books instead of 8, which fit better in its cache.

### Pipeline: latency

Orders are sent on a fixed schedule. Each cell shows typical / p99 in nanoseconds, on the equally busy input.

| Orders per second | Bare engine | 1 worker | 2 workers | 4 workers |
|---|---|---|---|---|
| 0.5 M | 167 / 833 | 333 / 1,042 | 417 / 3,625 | 500 / 1,125 |
| 1 M | 125 / 708 | 292 / 917 | 292 / 1,042 | 417 / 958 |
| 2 M | 125 / 625 | 292 / 833 | 292 / 3,000 | 375 / 917 |
| 4 M | 125 / 708 | 375 / 1,833 | 333 / 1,167 | 375 / 917 |
| 6 M | 250 / 5,708 | overloaded | 375 / 3,625 | **417 / 917** |
| 8 M | overloaded | overloaded | 458 / 2,042 | **417 / 1,000** |
| 10 M | overloaded | overloaded | unstable 13/15 | **458 / 1,208** |

*Overloaded* means at most 7 of the 15 rounds finished on time. *Unstable 13/15* means 13 did, which is too few for a number I trust.

- **19.2 M is the flat-out maximum.** On a schedule, 4 workers kept up with 10 M in all 15 rounds. That is the highest rate I tested.
- **One open question:** with 2 workers, p99 is higher than with 1 or 4 at most rates. I don't know why yet.

### Conclusion

Adding more threads didn't make each order faster. In the pipeline, every order also has to pass through the dispatcher, two SPSC queues and the aggregator. At 1 million orders per second, that added about 170 ns to a typical order with 1 worker, and about 290 ns with 4 workers.

What the extra workers did improve is throughput. With evenly spread symbols, 2 workers handled 1.41x as many orders per second as the bare engine, and 4 workers handled 2.65x. So at low load, the pipeline costs latency. It only pays off when there are more orders than one thread can handle.

**The bare engine is the better choice when:**
- **Latency matters most and one thread can keep up.** At 4 million orders per second, its p99 was 708 ns, against 917 ns with 4 workers.
- **Most orders are for one symbol.** A symbol can't be split between workers, so with a single symbol, 4 workers were more than 2 times slower.

**Several workers are the better choice when:**
- **Orders are spread over many symbols,** so every worker has something to do.
- **There are more orders than one thread can handle.** At 8 million orders per second, 4 workers kept up in all 15 rounds, and the bare engine in none.

When one symbol got half of all orders, 4 workers were only 1.45x as fast, because one worker gets most of the work.

With 4 workers, the main limit was passing messages between threads, not matching. Making the queues cheaper in [experiment 2](experiments/02-cached-cursors.md) raised the maximum from 10.9 to 19.7 million orders per second.

### Experiments to improve performance

More experiments are in progress.

**Experiment 1: removing empty price levels**

The book used to keep a price level after its last order was gone, so finding the best price meant walking past every empty level in front of it. Erasing empty levels fixed that:

| Add and cancel one order, after the price has moved through | Before | After | |
|---|---|---|---|
| 100 levels | 184 ns | 39 ns | 4.7x faster |
| 1,000 levels | 1,676 ns | 39 ns | 43x faster |
| 10,000 levels | 22,883 ns | 41 ns | **560x faster** |

The time no longer depends on how far the price has moved. This is a worst case I built on purpose. In simulated order flow, a typical message took 21% less time in `mixed` and 6% less in `market`.

[Read the full experiment](experiments/01-empty-price-levels.md)

**Experiment 2: caching the queue cursors**

Every push and pop used to read a cursor that another thread keeps changing, so the cache line had to move between cores again and again (true sharing). Now each side keeps its own copy, and only reads the real cursor when the queue looks full or empty. With 4 workers at full speed, that cut these reads from 5.2 to 1.2 per order:

| 4 workers, 8 equally busy symbols | Before | After | |
|---|---|---|---|
| Maximum throughput | 10.9 M/s | 19.7 M/s | **81% more** |
| Typical order at 1 M orders/s | 542 ns | 417 ns | 23% less |
| p99 at 1 M orders/s | 1,250 ns | 958 ns | 23% less |

[Read the full experiment](experiments/02-cached-cursors.md)

**Experiment 3: packing orders closer together**

An order took 128 bytes, although its fields only need 96. Without the empty space, more orders fit in the cache. That made books with 100,000 or more live orders about 5 to 6% faster, and each book needs 32 MB less memory.

Another scenario became up to 12% faster, but not because of the packing: a control version without it was just as fast.

[Read the full experiment](experiments/03-packing-orders.md)

## How it is measured

- **Right answers first.** Before timing anything, both benchmarks compare the output with the reference book. If a single event is wrong, nothing is timed.
- **Waiting counts.** Latency starts when an order *should* have been sent, not when it was. If one order is slow, the ones stuck behind it are slow too. Leaving that out is a common mistake called coordinated omission.
- **Same orders for everyone.** The bare engine and the pipeline get identical orders, on the same schedule.
- **Bad luck is shared.** The pipeline benchmark measures every setup once per round, in a new random order. The engine benchmark runs every scenario once per round.
- **Official or not.** A report says so itself when its numbers shouldn't be quoted, for example on battery or with uncommitted code.

## How it is tested

101 tests. 97 of them also run in two extra builds: one that looks for memory errors and undefined behaviour, and one that looks for data races. The other 4 count heap allocations, which only works in the normal build.

- **Random testing:** 400,000 random requests, some wrong on purpose, go to both the engine and the reference book. After every request the events must be identical.
- **Pipeline:** the same comparison with 1, 2, 4 and 8 workers. The first three also run with queues of only 2 slots, so that the threads keep having to wait for each other.
- **The benchmark itself:** a fake clock and a fake engine with a known speed check that it reports the right numbers.

## Try it

You need CMake 3.24 or newer, Ninja and a C++20 compiler. The first build downloads GoogleTest. I have only tested it on macOS with Apple clang.

```bash
cmake --preset release
cmake --build --preset release
./build/Nexus                  # a small demo
ctest --preset release         # all tests
```

The sanitizer builds are called `asan` and `tsan`:

```bash
cmake --preset tsan && cmake --build --preset tsan && ctest --preset tsan
```

Benchmarks:

```bash
zsh bench/run.sh --quick       # tests and both benchmarks, about 2 minutes
zsh bench/run.sh               # the full version, about 10 minutes
```

Using the pipeline in your own code:

```cpp
#include <cstdio>
#include <vector>

#include "matching/event_text.h"
#include "matching/matching_engine.h"
#include "pipeline/pipeline.h"

using namespace Nexus;

// receives the results, on the aggregator's thread
struct Printer {
    void event(const pipeline::OutboundMessage &message, core::SequenceNumber global_sequence) {
        std::printf("%llu %s\n", static_cast<unsigned long long>(global_sequence), matching::to_string(message.event).c_str());
    }
    void order_done(const pipeline::OutboundMessage &) {} // called once per order, after its last event
};

int main() {
    const std::vector<core::Symbol> symbols{core::make_symbol("AAPL"), core::make_symbol("MSFT")};
    Printer output;
    pipeline::Pipeline<matching::MatchingEngine<>, Printer> pipeline(symbols, 2, output); // 2 workers

    // prices are whole numbers, in units of 0.0001: this is 150.25
    // the last argument is when the order was due, which is only needed to measure latency
    pipeline.dispatch({.symbol = symbols[0], .order_id = 1, .side = core::Side::BUY, .price = 1'502'500, .quantity = 100}, 0);
    pipeline.stop(); // returns once every order has come out
}
```

## Finding your way around

| Folder | What's in it |
|---|---|
| `src/core/` | Memory pool, recycling buffer, SPSC queue, basic types |
| `src/matching/` | Order book and matching engine |
| `src/pipeline/` | Dispatcher, workers and aggregator |
| `bench/` | Both benchmarks |
| `tests/`, `support/` | Tests, and the reference book they compare with |
| `experiments/` | Written-up performance experiments |

- [Architectural Decision Guide](Order%20Book%20Matching%20Engine%20-%20Architectural%20Decision%20Guide.md): why things are built the way they are
- [UML Diagrams](Order%20Book%20Matching%20Engine%20-%20UML%20Diagrams.md): how the parts fit together, including every step of the pipeline

## Limitations

- The order flow is generated, not recorded from a real exchange, and everything was measured on one laptop.
- macOS can't tie a thread to a core, so results vary more than on a tuned Linux server.
- There is no networking, no risk checks and no saving to disk.
- A trader can trade with their own orders.
- All symbols must be known at startup, and with the default sizes each book takes about 290 MB.
- A single order that causes more than 262,144 events stops the program. The limit can be changed.

## Credits

Based on [Rivaan Ranawat's stock exchange](https://github.com/RivaanRanawat/stock_exchange).

I built the first version of the matching engine by following [Part 1 of his series](https://www.youtube.com/watch?v=Yzkdjw7LorE). After that I found and fixed several bugs, wrote a test suite and benchmarks, added a multi-threaded pipeline and started running performance experiments.
