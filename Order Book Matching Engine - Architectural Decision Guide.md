# Order Book Matching Engine: Architectural Decision Guide

A record of **what** was built in Nexus and **why**, following the *Inside a Stock Exchange* series (Part 1: Low Latency Matching Engine in C++).

Each decision has the reasoning behind it. Entries marked **⚠ Correction** fix an earlier misunderstanding. Entries marked **➕ Added** cover things that were missing from the first notes.

---

## 0. The guiding principle

> **Pay every cost up front, at startup or compile time, so the hot path is predictable.**

In a matching engine, the *worst-case* latency (the tail: p99, p99.9) matters more than the average. Almost every decision below removes a *source of unpredictability* from the hot path:

| Source of unpredictability | Removed by |
|---|---|
| Heap allocation (`malloc` / `new`) | Memory pool, fixed-size types |
| Floating-point rounding | Integer fixed-point prices |
| Exceptions | `-fno-exceptions`, `noexcept` |
| Cache misses / line straddling | Alignment, compact types |
| Locks / thread contention | One thread owns each structure; SPSC queues between threads |
| Branch mispredictions | `[[unlikely]]` on error paths, simple control flow |

When in doubt about a new decision, ask: *does this add an unpredictable cost to the hot path?*

---

## 1. Build system (CMake)

### 1.1 C++20, required, with no fallback
```cmake
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
```
- `CMAKE_CXX_STANDARD 20` asks for C++20.
- `CMAKE_CXX_STANDARD_REQUIRED ON` makes configuration **fail loudly** if the compiler can't do C++20. Without it, CMake quietly falls back to an older standard and you get confusing errors later.
- `target_compile_features(... cxx_std_20)` states the same requirement on the target itself, so anything linking to `Nexus_project` inherits it.

### 1.2 No compiler extensions
```cmake
set(CMAKE_CXX_EXTENSIONS OFF)
```
- This passes `-std=c++20` instead of `-std=gnu++20`.
- It keeps the code portable, standard C++. GNU extensions (variable-length arrays, some builtins) would compile on clang or GCC and then break somewhere else.

### 1.3 Dependencies through FetchContent
```cmake
include(FetchContent)
```
**⚠ Correction:** FetchContent downloads dependencies at **configure time** (`cmake -S . -B build`), not compile time, and stores them in `build/_deps/`. It has nothing to do with runtime latency, because a compiled program never fetches dependencies at runtime anyway.

The real reasons to use it:
- **Reproducibility:** pin an exact version (`GIT_TAG v1.15.2`, never a branch), so every machine builds the same code.
- **No system installs:** nobody needs to `brew install` the right version of GoogleTest.
- **Offline rebuilds:** after the first fetch, set `FETCHCONTENT_FULLY_DISCONNECTED=ON` to build from the local copy without network access.

Dependency declarations live in `cmake/Dependencies.cmake` to keep the main `CMakeLists.txt` clean.

### 1.4 ➕ An INTERFACE library as a shared settings bundle
```cmake
add_library(Nexus_project INTERFACE)
```
- An `INTERFACE` library compiles nothing itself. It's a **bundle of settings** (include paths, C++ standard, warnings, flags).
- Every executable (`Nexus`, the tests and both benchmarks) links to it with `target_link_libraries(... PRIVATE Nexus_project)` and inherits all those settings. You change a flag in one place.
- It fits a mostly header-only codebase: the core (`types.h`, `memory_pool.h`, the queue, the order book) is headers, and each executable is one `.cpp`.

### 1.5 ➕ Warnings and `-fno-exceptions`
| Flag | Why |
|---|---|
| `-Wall -Wextra -Wpedantic` | Catch bugs and non-standard code at compile time |
| `-fno-exceptions` | Exception support adds unwinding tables and cold code that compete with hot-path code for instruction cache, and a thrown exception has unbounded latency. Errors are returned as values instead (`nullptr`, status enums). |

With exceptions off, a failed allocation at startup (`std::make_unique`) **aborts** the program. That's acceptable: if the engine can't get its memory at startup, it shouldn't run.

### 1.6 ➕ `compile_commands.json`
`CMAKE_EXPORT_COMPILE_COMMANDS ON` writes the exact compile flags for each file. Editors and clangd read it to know you're using C++20 and where `src/` headers live.

### 1.7 ➕ Always build Release for performance work
```bash
cmake --preset release && cmake --build --preset release && ctest --preset release
```
- Without `CMAKE_BUILD_TYPE`, CMake builds with **no optimisation**. Benchmarks would be meaningless.
- A typo such as `CMAKE_BUILT_TYPE` is **silently ignored**, so `CMakeLists.txt` now falls back to Release when no type is set.
- `CMakePresets.json` stores the settings by name. `asan` and `tsan` build the same tests with sanitizers, for memory errors and data races.

---

## 2. Core types (`src/core/types.h`)

### 2.1 No floating point for money
```cpp
using Price = std::int64_t;
inline constexpr Price PRICE_SCALE = 10'000;   // 4 decimal places
```
- `0.1 + 0.2 != 0.3` in floating point. Rounding errors in prices mean orders that should match don't, or match at the wrong price.
- **Fixed-point:** store `$123.4567` as the integer `1'234'567`. Integer comparisons are exact and fast.
- ➕ `int64_t` with scale 10'000 covers prices up to about ±922 trillion, far more than needed.
- ➕ ⚠ Watch for **overflow when multiplying**: `price * quantity` (notional value) can exceed `int64_t` for large orders. Use `__int128` or check bounds when computing notional values.
- ➕ `Price` is **signed** on purpose: price differences and some instruments (spreads, futures) can be negative.

### 2.2 Small, explicit integer types
| Type | Underlying | Reason |
|---|---|---|
| `Price` | `int64_t` | fixed-point, signed |
| `Quantity` | `uint32_t` | 4 billion shares per order is plenty |
| `OrderId`, `MatchId` | `uint64_t` | never wraps in practice |
| `SequenceNumber` | `uint64_t` | the order of events **within one book**, needed for replay and determinism. Each book has its own counter, so two symbols can both have an event #1 |
| `TimeStamp` | `uint64_t` | nanoseconds since epoch |
| `ParticipantId` | `uint32_t` | a number, never a username string |

- ➕ Type aliases make intent readable (`Price` vs a bare `int64_t`). Note that they're **not type-safe**: a `Quantity` can still be passed where an `OrderId` is expected. Strong types (wrapper structs) would fix that, at the cost of more code.

### 2.3 Enums are `enum class : std::uint8_t`
- `enum class`: no implicit conversion to `int`, and names are scoped (`Side::BUY`).
- `: std::uint8_t`: each enum takes **1 byte** instead of the default 4. That matters when it sits inside `Order` and in network messages.

➕ **Design note on `OrderType`:** it currently mixes three different concepts:
- **order type:** `LIMIT`, `MARKET`, `STOP`, `STOP_LIMIT`, `ICEBERG`
- **time-in-force (how long it lives):** `IOC`, `FOK`, `GTC`
- **flag:** `POST_ONLY`

Real exchanges usually keep these separate (a "limit order, IOC, post-only" is one order). Follow the video for now, but expect to split them if you support combinations.

### 2.4 Fixed-size `Symbol` instead of `std::string`
```cpp
using Symbol = std::array<char, 8>;
```
⚠ **Correction / refinement:** the main reason isn't the 24 bytes of metadata (that's correct for libc++ on this Mac; it's 32 bytes in GCC's libstdc++). The **important** reasons are:
1. **`std::string` is not trivially copyable.** It owns heap memory, so it can't be `memcpy`'d into a queue or a network buffer. This is the deciding reason.
2. **No heap allocation.** Long strings allocate. A `std::array` never does.
3. **Fixed size:** 8 bytes, known at compile time, so it fits neatly in a struct layout.
4. **Cheap comparison:** 8 bytes can be compared in one or two instructions.

`make_symbol` zero-pads short symbols and **silently truncates** anything longer than 8 characters (for example `"BRK.B.XYZ"`). Symbols should be validated at the system's edge, before they reach the engine.

### 2.5 `std::string_view` only at the edges, never stored
⚠ **Correction / refinement:** `std::string_view` is 16 bytes (pointer + length; checked on this machine), but the key property is that it is **non-owning**: it points at someone else's characters.
- ✅ Use it as a **function parameter** (`make_symbol(std::string_view)`) or **return value** (`symbol_view`) to read text without copying or allocating.
- ❌ Never **store** it in an `Order`, a queue message or a network message. The memory it points to can disappear, leaving a dangling pointer, and the pointer is meaningless on another thread or machine anyway.

So the rule is: **store `Symbol`, pass `string_view`**.

### 2.6 Trivially copyable, enforced with `static_assert`
```cpp
static_assert(std::is_trivially_copyable_v<Symbol>);
```
- **Trivially copyable** means copying the raw bytes (`memcpy`) produces a valid copy: no custom copy constructor or destructor, and no owned resources.
- This is required for anything that goes into the **SPSC queue**, a **network message** or the **memory pool**.
- `static_assert` checks it at **compile time**. If someone adds a `std::string` field later, the build fails instead of the program corrupting memory.
- ➕ The assertions on primitive aliases (`int64_t` and so on) always pass. They become **really valuable on structs** such as `Order`, `Trade` and the queue message types. Add one under every struct that crosses a thread or the network.

### 2.7 Field size vs padding
⚠ **Refinement of "smaller types don't matter much because of padding":** padding depends on **field order**, so smaller types do matter if you lay fields out well.

```cpp
struct Bad  { uint8_t side; uint64_t id; uint8_t type; uint32_t qty; }; // 24 bytes
struct Good { uint64_t id; uint32_t qty; uint8_t side; uint8_t type; }; // 16 bytes
```
- The compiler gives each field its **natural alignment** (`uint64_t` → 8, `uint32_t` → 4, and so on) and pads to satisfy it.
- **Ordering fields from largest to smallest** minimises padding.
- Keep fields that are used together (price, quantity) next to each other so they share a cache line.
- Check layouts with `static_assert(sizeof(Order) == N)` so you notice if a change makes the struct grow.

---

## 3. Memory pool (`src/core/memory_pool.h`)

### 3.1 Why a pool: no heap allocation on the hot path
- All memory for orders is reserved **once at startup**. On the hot path, "allocating" an order just takes a slot off a list.
- **⚠ Refinement on `malloc`:** `malloc` doesn't make a syscall on every call (it usually serves requests from memory it already holds). The problem is that its cost is **unpredictable**:
  - it occasionally makes a syscall (`mmap` / `brk`) to get more memory, which is very slow,
  - it may take internal locks,
  - its search time depends on the fragmentation state,
  - freed memory spreads objects around, hurting cache locality.
- A pool has the **same cost every time**: a few instructions.

### 3.2 When the memory is created
**⚠ Correction:** the slots are **not** created at compile time. They're allocated on the **heap, once, at startup** (in the constructor, with `std::make_unique<Slot[]>(N)`). What's known at compile time is the *size* (`N`, `sizeof(T)`), not the memory itself.

The rule is "**no allocation after startup**", not "no `new` ever". Note the difference:
- `new T` / `malloc`: **heap allocation**. Avoid it on the hot path.
- **placement new** (`new (ptr) T(...)`) or `std::construct_at(ptr, ...)`: builds an object **in memory you already have**. This is how a pool is *meant* to be used, and it costs no allocation.

### 3.3 Capacity `N` as a template parameter
```cpp
template <typename T, std::size_t N, std::size_t SlotAlignment = 128U> class MemoryPool;
```
- `N` is a compile-time constant, so the compiler can treat it as a literal.
- Benefits: constant folding, loop unrolling, and replacing `% N` with `& (N - 1)`.
- ⚠ **Refinement:** the modulo-to-bitmask trick only works when **`N` is a power of two**, and only where the code uses modulo. The pool itself doesn't use modulo, so this benefit really belongs to the **SPSC ring buffer**. For the pool, the main gain is that sizes are fixed and checkable at compile time (`static_assert(N > 0)`).
- "Loops in parallel" is more precisely **vectorisation** (SIMD). The pool's only loop is in initialisation, which isn't on the hot path.

### 3.4 Cache-line-aligned slots
```cpp
template <typename T, std::size_t N, std::size_t SlotAlignment = 128U>
class MemoryPool {
    struct alignas((alignof(T) > SlotAlignment) ? alignof(T) : SlotAlignment) Slot {
        std::array<std::byte, sizeof(T)> storage{};
    };
    // ...
};
```
How it works:
- `alignof(T)` is T's **alignment requirement** (1, 2, 4 or 8 for normal structs). It comes from T's fields, **not** its size.
- The expression is `max(alignof(T), SlotAlignment)`. By default that is 128, unless T was explicitly declared with a larger `alignas`.
- `sizeof(Slot)` is rounded up to a **multiple of the alignment**, so with the default each slot starts on a cache line and no two slots share one.
- 128 is used because **Apple Silicon (M4 Pro) has 128-byte cache lines** (`sysctl hw.cachelinesize`). x86 uses 64.

| `sizeof(T)` | `sizeof(Slot)` by default | Cache lines per slot (128 B lines) |
|---|---|---|
| 24 | 128 | 1 |
| 128 | 128 | 1 |
| 130 | 256 | 2 |

What the default buys:
- **No line straddling:** a slot never touches more lines than its size requires.
- **No false sharing:** two threads using neighbouring slots never fight over one line.

⚠ **The cost is memory.** The pool is single-threaded (3.9), so **false sharing can't happen inside it**, and the space between objects is simply unused. A 24-byte `T` takes 128 bytes per slot (81% unused), so fewer objects fit in the cache.

**That's why orders are packed.** The order pool passes `alignof(Order)` as `SlotAlignment`, so its slots have no gaps:
```cpp
core::MemoryPool<Order, OrderCapacity, alignof(Order)> order_pool_{};
```

| Order pool | Per order | 1,000,000 orders | Orders that cross a 128 B line |
|---|---|---|---|
| Before | 128 bytes | 128 MB | none |
| Packed | 96 bytes | 96 MB | half |

- [Experiment 3](experiments/03-packing-orders.md) compared the two. Books with 100,000 or more live orders became about 5 to 6% faster.
- Price levels keep the default. There are far fewer of them, so packing them would save little.

**Why is the default 128 even on x86?** Aligning to 128 is never *worse* on x86:
- 128 is a multiple of 64, so every slot also starts on a 64-byte boundary. A T still uses the minimum number of 64-byte lines and never straddles an extra one.
- Intel's **adjacent-line prefetcher** often fetches 64-byte lines in 128-byte-aligned pairs, which is why many low-latency libraries (for example Facebook's Folly) separate data at 128 bytes on x86 too.
- Switching to 64 would make things **worse** on Apple Silicon: a slot could start halfway through a 128-byte line and straddle two.
- The only cost on x86 is memory for small T.

So 128 is a good default for both platforms. A pool with many small objects can choose a smaller value, as the order pool does.

### 3.5 Free list: O(1) allocate and deallocate
- The free list is a singly linked list of unused slots.
- `allocate()` **pops** the head and `deallocate()` **pushes** onto the head. Both take a few instructions with no search.
- ➕ It's **LIFO**, which is a cache bonus: the slot you get back is the one most recently freed, so it's probably still **hot in cache**.
### 3.6 Intrusive free list: zero extra memory
- A free slot holds no object, so its own storage holds the `FreeNode* next` pointer. The list lives **inside** the free slots.
- A non-intrusive list (such as `std::list<Slot*>`) needs separate nodes, which means **extra memory and its own allocations**, defeating the purpose.
- This is why `static_assert(sizeof(T) >= sizeof(void*))` exists: the slot must be large enough to hold a pointer while free. A second assert checks that the slot is **aligned** for a pointer, which matters now that a pool can choose a smaller `SlotAlignment`.

### 3.7 Non-copyable, non-movable
- Copy and move constructors and assignment operators are `= delete`.
- Copying would mean two pools believing they own the same slots, causing double allocation and corruption.
- The engine also hands out raw `T*` pointers into the slots. Those pointers must stay valid for the pool's whole lifetime, so the pool should live in one fixed place.

### 3.8 `[[unlikely]]` on failure paths
```cpp
if (free_list_head_ == nullptr) [[unlikely]] { return nullptr; }
```
- This tells the compiler the branch is rare, so it **moves the cold code out of line**. The hot path becomes a straight run of instructions, which is better for the instruction cache.
- ⚠ **Refinement:** it mainly affects **code layout**. Modern CPUs' branch predictors learn at runtime regardless of hints. The gain is real but modest. Use it only for genuinely rare paths (errors, pool exhaustion), never as a guess.

### 3.9 No locks: one pool per thread
- Locks cost time even without contention, and under contention their cost is unbounded. That's unacceptable on the hot path.
- Each thread gets **its own pool**. The engine thread is the only one that ever touches the order pool.
- Data crosses threads **only through SPSC queues** (section 4), as copied, trivially copyable messages, never as pointers into another thread's pool.

### 3.10 ➕ Pool exhaustion
- When the pool is full, `allocate()` returns `nullptr`. It never grows and never calls `malloc`.
- Callers **must** handle that, typically by rejecting the order. Choose `N` from the maximum number of resting orders you expect, plus headroom.

### 3.11 ➕ Object lifetime: construct and destroy
- `allocate()` returns raw storage cast to `T*`, but **no `T` has been constructed in it yet**.
- Before using it, construct the object: `std::construct_at(ptr, args...)` or `new (ptr) T(args...)`.
- `deallocate()` calls the destructor (`std::destroy_at`) before returning the slot to the list. Construction and destruction should be symmetric.

### 3.12 ➕ Catching reads after free
- Reading an object after `deallocate()` is undefined behaviour, but it often **looks fine**: only the first 8 bytes are overwritten (by `next`, 3.6), and the rest still holds the old values.
- AddressSanitizer normally catches this, but it only watches the **heap**. The pool never returns its memory to the heap, so to ASan every slot is always valid.
- So in ASan builds the pool **poisons** a slot when it's freed and unpoisons it when it's handed out again. Any read in between stops the program with a report.
- In normal builds the macros expand to nothing, so there's no cost.
- **The habit it enforces:** copy what you still need *before* `deallocate()`, as `retire_order()` does with `side`.

---

## 4. SPSC queue (`src/core/spsc_queue.h`)

### 4.1 Why an SPSC queue
- **S**ingle **P**roducer, **S**ingle **C**onsumer: exactly **one** thread pushes and exactly **one** thread pops.
- Nexus will have several threads (for example a network gateway thread receiving orders and the engine thread matching them). They need a way to hand data to each other.
- A queue protected by a mutex would work, but:
  - taking a lock costs time even when nobody else wants it,
  - when the other thread *does* hold it, you wait for an **unbounded** amount of time (it may even be descheduled by the OS),
  - both cost latency on the hot path.
- With only one writer per piece of shared state, the queue needs **no locks and no compare-and-swap**:
  - the **producer** is the only one that writes slots and the `tail` cursor,
  - the **consumer** is the only one that writes the `head` cursor,
  - a slot is only read by the consumer **after** the producer has finished writing it.
- Each thread just does plain atomic loads and stores. It's the cheapest correct way to move data between two threads.

### 4.2 Ring buffer with power-of-two capacity
```cpp
static_assert((N & (N - 1U)) == 0U, "SPSCQueue size must be a power of 2");
static constexpr std::size_t MASK = N - 1U;
buffer_[tail & MASK] = value;
```
- The queue is a **ring buffer**: a fixed `std::array<T, N>` reused in a circle. It's allocated once and there's no allocation on push or pop.
- The cursors keep counting up forever, and the slot index is `cursor % N`.
- **Why a power of two:** `%` compiles to a division, which takes tens of cycles. When N is a power of two, `cursor % N == cursor & (N - 1)`, a single-cycle bitwise AND. With N = 8 (MASK = `0b0111`):

  | cursor | `cursor & MASK` | slot |
  |---|---|---|
  | 5 (`0b0101`) | `0b0101` | 5 |
  | 8 (`0b1000`) | `0b0000` | 0 (wrapped around) |
  | 13 (`0b1101`) | `0b0101` | 5 |

- **Why `N & (N - 1) == 0` tests it:** a power of two has exactly one `1` bit (`0b1000`). Subtracting 1 flips it and every bit below it (`0b0111`), so the AND is 0. Any other number keeps at least one bit in common.
- This is where making `N` a template parameter (3.3) **really pays off**: `MASK` is a compile-time constant baked into the instruction.

### 4.3 Each cursor on its own cache line
```cpp
struct alignas(128) Cursor {
    std::atomic<std::uint64_t> value{0};
};
Cursor head_{};  // written by the consumer only
Cursor tail_{};  // written by the producer only
```
- `head` and `tail` are 8 bytes each. Without the alignment they would sit side by side in **one** cache line.
- The producer writes `tail` on every push and the consumer writes `head` on every pop, from **different cores**.
- A core must own a cache line exclusively to write to it. So each write steals the line from the other core, and the other core's next access misses. The line bounces back and forth on every operation (**false sharing**), even though the two threads never touch the same variable.
- `alignas(128)` puts each cursor at the start of its **own** 128-byte line (the cache line size on Apple Silicon, and also a good choice on x86 because of Intel's adjacent-line prefetch).
- ⚠ **Compare with the memory pool (3.4):** there, false sharing *couldn't* happen because the pool is single-threaded. Here it **would** happen, because two threads write the two cursors. This is the textbook case alignment is meant for.

### 4.4 Atomics: no torn reads, no data races
- A **data race** is two threads accessing the same memory at the same time, at least one writing, without synchronisation. In C++ that's **undefined behaviour**: the compiler may assume it never happens and optimise accordingly (for example keeping the value in a register and never re-reading it).
- `std::atomic<std::uint64_t>` guarantees:
  1. **Indivisibility:** a reader sees either the old value or the new one, never half of each (a "torn" read).
  2. **Visibility:** the compiler must actually perform the load or store in memory. It can't cache the value in a register forever or optimise it away.
  3. **Ordering control** through the `std::memory_order` argument (4.5).
- On both x86 and ARM, an aligned 8-byte atomic load or store is lock-free: an ordinary instruction plus, depending on the ordering, a little extra constraint.

### 4.5 Release/acquire: making the item's data visible
The core problem: the producer does **two** things, writing the item into the slot and then advancing `tail`. The consumer must never see the new `tail` *before* the item's bytes are in place.

- ⚠ **Both the compiler and the CPU can reorder memory operations.** The compiler reorders for optimisation; the CPU reorders through store buffers and out-of-order execution. **ARM (your Mac) reorders much more aggressively than x86**, so code missing the right ordering may appear to work on x86 and fail on your Mac.
- `memory_order_release` on a **store** means *every read and write I did before this store becomes visible before the store itself*. "I'm done, publish."
- `memory_order_acquire` on a **load** means *nothing I do after this load may be moved before it*. And if this load sees a value written by a release store, I see everything that thread did before it.
- Together they form a **happens-before** link:

```
Producer (push)                              Consumer (pop)
buffer_[tail & MASK] = value;   ─┐
tail_.store(tail + 1, release); ─┴─ sync ─→  tail = tail_.load(acquire);
                                             value = buffer_[head & MASK];   // guaranteed to see the full item
```

- ⚠ **The pairing works in both directions.** It doesn't only protect the item going from producer to consumer:
  - **In `pop`:** acquire on `tail` pairs with the producer's release on `tail`, meaning *the producer has finished writing this slot, so I can read it*.
  - **In `push`:** acquire on `head` pairs with the consumer's release on `head`, meaning *the consumer has finished **reading** this slot, so I can safely overwrite it*. Without it, the producer could overwrite a slot while the consumer is still copying out of it.
- **Why not the default (`memory_order_seq_cst`)?** Sequential consistency adds a single global order of all atomic operations across all threads. That needs heavier instructions or fences (for example `xchg` / `mfence` for stores on x86). The SPSC queue only needs pairwise producer–consumer ordering, so release/acquire is enough and cheaper.

### 4.6 Relaxed loads of your own cursor
```cpp
const auto tail = tail_.value.load(std::memory_order_relaxed);  // in push
const auto head = head_.value.load(std::memory_order_relaxed);  // in pop
```
- `memory_order_relaxed` still gives atomicity (no torn read) but **no ordering guarantees**.
- That's safe here because each thread loads its **own** cursor, which **only it ever writes**. There's no other thread's work to synchronise with, so the thread always sees its own latest write.
- It's the cheapest atomic load, so it compiles to a plain load instruction.
- General rule: use the **weakest ordering that's still correct**, and write down *why* it's correct, because memory-ordering bugs are some of the hardest to reproduce.

### 4.7 `[[unlikely]]` on full and empty
```cpp
if (tail - tail_.cached_other == N) [[unlikely]] { ... }  // looks full
if (head_.cached_other == head)     [[unlikely]] { ... }  // looks empty
```
- `cached_other` is explained in 4.10. The hint is the same idea as in the memory pool (3.8): the compiler places the rare branch out of line, so the normal path (there's room, there's data) is a straight run of instructions.
- It assumes a queue that's **rarely full or empty**. A consumer that spins on an often-empty queue makes "empty" the *common* case, so check the hint still matches reality once the threads are wired up. A wrong hint makes the common path slower.

### 4.8 `bool pop(T&)` instead of `std::optional<T>`
```cpp
bool pop(T& value) noexcept;
```
- `pop` reports success as a `bool` and writes the item into a variable the **caller** provides.
- The alternative `std::optional<T> pop()` returns a T plus an "is present" flag (plus padding) by value. For small, trivially copyable T, compilers often handle it well, but the out-parameter style:
  - lets the caller **reuse the same variable** in a tight loop,
  - keeps the return value a single register-sized `bool`,
  - is the common style in low-latency code (and works without exceptions).
- ⚠ The reference doesn't avoid the copy. `value = buffer_[head & MASK];` **does copy** the item, exactly once, from the ring buffer into the caller's variable. It has to: the slot is about to be handed back to the producer and overwritten. What the reference avoids is a second copy or temporary on the way out.

### 4.9 `[[nodiscard]]`
```cpp
[[nodiscard]] bool empty() const noexcept;
```
- C++17 attribute: the compiler **warns** if a caller ignores the return value.
- It catches bugs such as calling `queue.empty();` and thinking it empties the queue, or calling `push(x);` and never checking whether it failed.
- Use it on any function whose return value is the whole point (queries, `allocate()`, `push` / `pop` results).

### 4.10 Keep a copy of the other side's cursor
```cpp
if (tail - tail_.cached_other == N) [[unlikely]] {                      // looks full, so get the real head
    tail_.cached_other = head_.value.load(std::memory_order_acquire);
    if (tail - tail_.cached_other == N) { return false; }               // really full
}
```
- **The problem:** separate cache lines (4.3) stop *false* sharing, but the queue also has **true sharing**: both threads really need both cursors. The first version of `push` read `head` every time and `pop` read `tail` every time. The other thread keeps writing to that cursor, so each read may have to fetch the line from the other core.
- **The fix:** each side remembers the last value it saw. It only reads the real cursor when the queue *looks* full (`push`) or empty (`pop`).
- **Why an old copy is safe:** cursors only go up, so a copy is either right or too low.
  - An old `head` makes the queue look **fuller** than it is, so the producer never overwrites an unread message.
  - An old `tail` makes it look **emptier** than it is, so the consumer never reads a slot that isn't written yet.
- **Release/acquire still works (4.5).** The copy came from an acquire load, so everything the other thread did before that value is visible. Skipping later loads doesn't take that away.
- **The copy isn't atomic,** because only one thread uses it. It lives in the same cache line as the cursor that thread already owns.
- **When it doesn't help:** if the queue is full or empty all the time, the side that waits has to read the real cursor every time anyway.
- **Result:** 81% more throughput with 4 workers and evenly spread symbols. [Experiment 2](experiments/02-cached-cursors.md) has the measurements.

---

## 5. Order (`src/matching/order.h`)

### 5.1 Price-time priority
The matching rule that decides **who trades first**:
1. **Price priority:** the best price always trades first. For buys that's the **highest** bid, for sells the **lowest** ask.
2. **Time priority:** among orders at the *same* price, the **oldest** order trades first (first in, first out).

Example: asks at $10.01 (Alice, 9:00) and $10.00 (Bob, 9:05), then a buy at $10.01 arrives. Bob trades first: his price is better, even though Alice was earlier.

Prices get priority because that's fair to the incoming order (best deal). Time priority rewards whoever committed liquidity first and gives traders an incentive to post early.

### 5.2 The O(1) requirements drive the data structures
Every operation the engine does all day has to be **constant time**:

| Operation | How often | Structure that makes it O(1) |
|---|---|---|
| Add an order to the back of its price level | every new resting order | intrusive linked list with a `tail` pointer |
| Take the oldest order at the best price | every match | `head` pointer of the level |
| Cancel an order by `OrderId` | very often (most orders are cancelled, not filled) | **hash map** `OrderId → Order*`, then unlink from the list |

- Cancels are the reason a plain queue isn't enough. A queue only removes from the front, but cancels remove from **anywhere**. Without the hash map, finding the order would mean scanning the level (O(n)).

### 5.3 One flat struct, no polymorphism
An "object-oriented" design might use a class hierarchy:
```cpp
struct Order       { virtual void on_match(...) = 0; };
struct LimitOrder   : Order { ... };
struct IcebergOrder : Order { ... };
struct StopOrder    : Order { ... };
```
Nexus instead uses **one struct with every field any order type needs**, and a `type` field to tell them apart:
```cpp
struct Order { core::OrderType type; core::Quantity display_quantity; core::Price trigger_price; ... };
bool is_stop_order() const noexcept { return type == STOP || type == STOP_LIMIT; }
```
- Every order has the **same size**, so every order fits the same memory pool slot. A hierarchy would have different sizes per type.
- Behaviour is a cheap `switch` / `if` on a 1-byte field the CPU has already loaded, not a virtual call (5.4).
- Unused fields (for example `trigger_price` on a plain limit order) waste a few bytes. That's the price of a uniform layout, and it's usually worth it.

### 5.4 What a vtable is, and why it's undesirable here
**What it is:**
- When a class has `virtual` functions, the compiler creates **one table per class** in the program's read-only data: the **vtable**, an array of pointers to that class's versions of the virtual functions.
- Every **object** of that class gets a hidden extra field, the **vptr** (vtable pointer), usually at offset 0. It points to its class's vtable. That's how `order->on_match()` knows whether to run the limit or the iceberg version.

```
IcebergOrder object                    IcebergOrder vtable (one per class)
[ vptr ──────────────────────────────→ [ &IcebergOrder::on_match ]
  id                                   [ &IcebergOrder::on_cancel ]
  price ... ]
```

**What a virtual call costs:**
1. Load the vptr from the object.
2. Load the function pointer from the vtable, a **different** memory location that may be a cache miss.
3. Make an **indirect call** to that address. The CPU must *predict* the target; if order types arrive mixed, it mispredicts often (around 15–20 cycles each).
4. The compiler usually **can't inline** a virtual call, since it doesn't know the target at compile time. That blocks all the optimisations inlining enables.

**Why it's especially bad for Nexus:**
- **+8 bytes per order** for the vptr, which pushes the struct towards an extra cache line.
- **Not trivially copyable.** A class with virtual functions has a non-trivial copy constructor (the vptr must be set correctly), so orders could no longer be `memcpy`'d into SPSC queues or network messages (2.6).
- **The vptr is meaningless outside the process.** It's a raw address in *this* program's memory, so it can't be sent over the network or written to a journal for replay.
- **Different sizes per subclass** don't fit fixed-size pool slots, and push you back towards heap allocation (3.1).

**The `static_assert` that guards against it:**
```cpp
static_assert(std::is_standard_layout_v<Order>);
```
- A **standard-layout** type has no virtual functions, no virtual base classes and the same access control on all members. Its memory layout is exactly the fields you wrote, in order, plus padding, with **no hidden members**.
- If someone later adds a `virtual` function to `Order`, this assertion **fails the build** instead of silently adding a vptr and breaking the layout.

### 5.5 Field order decides layout and cache behaviour
Exact layout of the current `Order` (from the compiler's layout dump):

| Bytes | Field | Bytes | Field |
|---|---|---|---|
| 0–7 | `id` | 48–55 | `timestamp` |
| 8 | `side` | 56 | `type` |
| **9–15** | *padding (7)* | 57 | `status` |
| 16–23 | `price` | **58–59** | *padding (2)* |
| 24–27 | `quantity` | 60–63 | `participant_id` |
| 28–31 | `original_quantity` | 64–71 | `trigger_price` |
| 32–35 | `display_quantity` | 72–79 | `prev` |
| 36–39 | `hidden_quantity` | 80–87 | `next` |
| 40–43 | `peak_quantity` | 88–95 | `parent_level` |
| **44–47** | *padding (4)* | | |

- 83 bytes of data and 13 bytes of padding between fields. `sizeof(Order) == 96`, `alignof(Order) == 8`. A `static_assert` on the size fails the build if the struct grows.
- Padding between fields comes from **declaration order**: a 1-byte `side` followed by an 8-byte `price` forces 7 bytes of padding. Grouping fields from largest to smallest removes almost all of it (2.7).
- `Order` used to be `alignas(64)`. That rounded its size up to the next multiple of 64, so every order carried 32 bytes of **tail padding** and took 128 bytes. [Experiment 3](experiments/03-packing-orders.md) removed it.

**On your Mac (128-byte lines):** orders are packed next to each other (3.4), so four orders share three cache lines. Half of the orders fit in **one line**, the other half start in one and end in the next. Field order only matters for that second half.

**On x86 (64-byte lines):** the Order always spans **two lines**, with or without `alignas(64)`. When matching walks a price level it touches `quantity`, `next` and friends on every order, so you want those **hot** fields close together, and rarely used **cold** fields (`timestamp`, `trigger_price`, `original_quantity`) away from them. In the current order, `prev`, `next` and `parent_level` sit at 72–95, far from `quantity` at 24, so matching usually needs both lines.

**What about adjacent-line prefetching?** Intel CPUs often fetch a 64-byte line's 128-byte-aligned "buddy" automatically, which makes the two-line cost smaller than it looks. But:
- it only helps orders whose two lines form such a pair, which is half of them now that orders are packed,
- the buddy line goes into **L2, not L1**, so touching it is still an L1 miss (about 14 cycles instead of about 4),
- the prefetcher is a **hint**: it's throttled when memory bandwidth is busy and is often disabled on low-latency servers for predictability,
- the cold half still occupies cache space, so fewer orders fit.

**Order of value:** shrink or split the struct (cold fields in a separate array, so the hot Order fits 64 bytes) > reorder the fields (hot first) > nothing. Benchmark before and after; cache behaviour is hard to predict from first principles.

### 5.6 Intrusive links: the order *is* the list node
```cpp
Order* prev{nullptr};
Order* next{nullptr};
Level* parent_level{nullptr};
```
- A non-intrusive list (`std::list<Order>` or `std::list<Order*>`) allocates a **separate node** per element on the heap, with the links stored next to a pointer to (or copy of) the data. That breaks the no-allocation rule (3.1) and adds an extra pointer hop to reach the order.
- An **intrusive** list stores the links **inside the object itself**. The Order already lives in a pool slot, so linking it into a level costs **zero allocations**, just pointer writes.
- It's the same idea as the memory pool's intrusive free list (3.6), applied to the order book.
- `parent_level` is the back-pointer that lets a cancel reach the order's price level in O(1), without searching the book.

---

## 6. Level (`src/matching/level.h`)

### 6.1 A price level is an intrusive doubly linked FIFO queue
```cpp
struct alignas(64) Level {
    core::Price price;
    std::uint64_t total_quantity;
    std::uint32_t order_count;
    Order* head;  // oldest, matches first
    Order* tail;  // newest, joins here
    std::uint64_t hidden_quantity; // iceberg quantity not showing yet
};
```
- One `Level` per price on each side of the book. It holds every resting order at that price **in arrival order**, which is exactly time priority (5.1).
- **`total_quantity` is what the market sees, `hidden_quantity` is what icebergs still hold back.** Keeping both totals on the level lets a fill-or-kill check add up levels without visiting every order (11.5).
- **`head` = the oldest order** (next to trade), **`tail` = the newest** (where new orders join).
- **Why a linked list and not `std::vector` / `std::deque`?**
  - Cancels remove orders from the **middle**. A vector would need to shift every later element (O(n)); a linked list just re-links two neighbours (O(1)).
  - Orders already live in pool slots, so an **intrusive** list (5.6) links them without copying or allocating anything.
  - A vector would also invalidate pointers when it grows, which breaks the `OrderId → Order*` hash map.
- **Why *doubly* linked?** To unlink an order you need its **previous** node. With only `next` you'd have to walk from `head` to find it (O(n)). `prev` makes removal from anywhere O(1).
- **The trade-off: pointer chasing.** Walking a list means following `next` to wherever that order happens to be in memory, which can be a cache miss per order. A contiguous array would be friendlier to the prefetcher. Engines accept this because O(1) cancels matter more, and keeping orders in one compact pool keeps them reasonably close in memory.

---

## 7. Clocks (`src/core/clock.h`)

### 7.1 Two clocks for two different jobs

| | `LogicalClock` | `steady_clock` (`now_ns()`) |
|---|---|---|
| What it is | a counter: `++current_` | real elapsed nanoseconds from the OS |
| Gives you | a **deterministic order** of events | **real time** durations |
| Same input replayed → same values? | **yes** | no |
| Used by | sequencer, matching engine, business logic | TCP gateway heartbeats, timeouts, journal flush policy |

- **`LogicalClock`** answers "**which event came first?**". Every state-changing event gets the next number. Matching, time priority and sequence numbers depend on it.
- **`steady_clock`** answers "**how much real time has passed?**". "No heartbeat from this client for 5 seconds, disconnect it" needs real time; a counter can't tell you that.

### 7.2 Why business logic needs determinism
- An exchange must be able to **replay** its input log (the journal) and arrive at the **exact same** book, trades and outputs, for crash recovery, auditing, debugging and running a backup engine in sync.
- If matching used real time, replaying the same orders at a different speed (faster from a file, slower on a loaded machine) would produce **different timestamps**, and potentially different decisions.
- The logical clock depends only on the **sequence of inputs**, so the same input always produces the same output.

### 7.3 Monotonic clock vs wall clock
- A **wall clock** (`std::chrono::system_clock`) shows calendar time, the time on your watch. It can **jump backwards or forwards**: an admin changes the system time, NTP corrects drift, or daylight-saving settings change. Measuring `end - start` across a jump can give a **negative** duration or a huge spike.
- A **monotonic clock** (`std::chrono::steady_clock`) **never goes backwards**. It only measures elapsed time, which is what timeouts and latency measurements need.
- ⚠ The comment says "we need a **wall clock** that is monotonic". It's the other way around: a wall clock is **not** monotonic, which is exactly why `steady_clock` is used instead of `system_clock`.
- `steady_clock`'s starting point is **arbitrary** (usually machine boot). Its values are meaningful only as **differences** on the same machine during the same run. They can't be compared across machines or restarts, and they aren't calendar timestamps for trade reports.

---

## 8. Events (`src/matching/events.h`)

### 8.1 Event sourcing
The engine records everything that happens as a log of events: accepted, rested, rejected, reduced, partially filled, filled, cancelled, trade. That gives three things:
- **Crash recovery:** the log survives a crash, so state can be rebuilt from it.
- **Audit:** there's a complete, ordered record of what happened to every order.
- **Decoupling:** market data, logging and client notifications read events. They never need access to the book itself, and the engine doesn't need to know they exist.

⚠ **Events don't determine the engine's behaviour. They are its results.** The *inputs* (new order, cancel, modify) determine behaviour:

```
inputs (commands)  →  matching engine  →  events (results)
"buy 100 @ 10.00"                         OrderAccepted, Trade, OrderFilled
```

This leaves two ways to recover after a crash:

| Log | Recovery | Needs |
|---|---|---|
| inputs | run them through the engine again | a fully deterministic engine (7.2) |
| events | apply the recorded results to an empty book | events that describe every state change |

### 8.2 A tagged union instead of `std::variant`
```cpp
struct Event {
    EventType type;                                      // the tag: which payload is active
    union PayLoad { OrderAccepted ...; Trade ...; } payload;
};
```
- A union stores all its members in the **same memory**, so only one is valid at a time. `type` records which one.
- ⚠ **Trivial copyability isn't the difference.** `std::variant` is also trivially copyable when all its alternatives are, and both versions measured **72 bytes** on this Mac.
- What the union really gives:
  - an explicit 1-byte tag with names you chose, readable in a journal or network message,
  - a layout you control, rather than one that depends on the standard library,
  - no checked access and no "valueless by exception" state to think about.
- **The cost is safety.** `std::get` on a variant checks the tag. With a union, reading the wrong member is **undefined behaviour** and nothing warns you. Always check `type` first.

---

## 9. Order book (`src/matching/order_book.h`)

### 9.1 Two sorted maps, one per side
```cpp
using BidMap = std::pmr::map<core::Price, Level*, std::greater<core::Price>>;  // highest first
using AskMap = std::pmr::map<core::Price, Level*, std::less<core::Price>>;     // lowest first
```
- The best bid is the **highest** price and the best ask is the **lowest**. With opposite sort orders, `begin()` is the best price on both sides.
- Walking either map forwards visits prices from best to worst, which is price priority (5.1).

### 9.2 Tree or hash table?

| | `std::map` / `std::multimap` | `std::unordered_map` |
|---|---|---|
| Implementation | red-black tree | hash table |
| Lookup | O(log n) | O(1) **on average** |
| Sorted? | yes | no |
| Used for | price levels, stop orders | `OrderId → OrderRecord` |

- Price levels need **order** (what's the next best price?), so they use a tree.
- Order IDs only need **lookup** (where is order 123?), so they use a hash table.
- ⚠ The hash table's O(1) is an **average**. If many keys land in the same bucket, the worst case is O(n).
- **The trade-off:** both are node-based, so each step follows a pointer that may miss the cache. Flat arrays are the usual faster alternative, at the cost of more complex code.

### 9.3 A multimap for stop orders
- Stop orders are keyed by **trigger price**, and many orders can share one. `std::map` allows one value per key; `std::multimap` allows many.
- Entries with equal keys stay in **insertion order**, so time priority among stops at the same trigger price comes for free.
- The two sides sort in **opposite directions**: buy stops lowest trigger first, sell stops highest first. `begin()` is then always the next stop the price will reach (12.7).

### 9.4 Cached best bid and best ask
```cpp
Level* best_bid_{nullptr};
Level* best_ask_{nullptr};
```
- Nearly every operation asks for the best price: can this order match, would this post-only order cross, is the book empty?
- Caching the pointers answers that **without touching the tree**.
- **The cost:** they're duplicate state. Every change that adds or empties a best level must update them, or the engine matches against the wrong price.

### 9.5 `OrderRecord` remembers more than a pointer
```cpp
struct OrderRecord { Order* order; core::OrderStatus last_status; };
```
- Once an order finishes, its pool slot is reused, so the `Order` can't be asked what happened to it. `last_status` can outlive it.
- That lets the book:
  - detect a **reused order ID**, even after the original order is gone,
  - tell "this order never existed" (`ORDER_NOT_FOUND`) from "it already finished" (`ORDER_NOT_ACTIVE`).
- Finished IDs can't be kept forever, so the book remembers the last `RetiredHistoryCapacity` of them (65,536 by default). `remember_retired()` writes each finished ID into a ring buffer and erases the oldest one from the map.
- **The cost:** a small extra step for every finished order. Once an ID is forgotten, cancelling it gives `ORDER_NOT_FOUND`, and a new order could use it again.
- A modify at a new price cancels and re-adds the same ID. That is not a real finish, so it calls `release_order()` and the ID is not recorded.

### 9.6 `PriceLevelView`: a read-only snapshot
- It holds just a price and a quantity, copied by value.
- Outside code can display the book without receiving a `Level*`, which would let it modify the engine's data or keep a pointer that later becomes invalid.

---

## 10. Order book memory

### 10.1 PMR: choosing where containers allocate
- `std::map` and `std::unordered_map` allocate a node per element, normally from the global heap. That breaks the no-allocation rule (3.1).
- **PMR** (polymorphic memory resources, `std::pmr`) lets a container take its memory from a **resource you supply**. The container code stays the same.
- `RecyclingBuffer` (`src/core/recycling_buffer.h`) is our own resource. It allocates one large block at startup and hands it out node by node. The maps do **not** touch the global heap.
- **The cost:** each allocation goes through a virtual call (5.4), though it's far cheaper than an unpredictable `malloc`.

### 10.2 Fail instead of falling back to the heap
- The standard library's resources ask an **upstream** for more memory when they run out, and the default upstream is the global heap.
- `RecyclingBuffer` has no upstream. When it runs out it prints a message and **aborts**, so exhaustion is loud instead of becoming hidden heap allocations and latency spikes.
- The capacities are checked before anything is inserted, so this should never happen.

### 10.3 Freed memory is reused
The first version used `std::pmr::monotonic_buffer_resource`:
- Allocation just moves a pointer forward, which is about as fast as allocation gets.
- Deallocation does **nothing**. Erasing a map node doesn't give its space back.
- So capacity limits the **total number of inserts over the book's lifetime**, not the number of live entries. A book that never holds more than 100 orders still runs out eventually if it keeps inserting and erasing.

| | Monotonic buffer (before) | `RecyclingBuffer` (now) |
|---|---|---|
| Allocate | move a pointer | pop the free list, or move a pointer if it is empty |
| Free | nothing happens | node goes on the free list |
| Limited by | **total** allocations ever made | nodes alive **at once** |

With the default sizes, the monotonic version ran out after 174,762 stops on one side or 2.2 million orders, even with an almost empty book.

- It works like the memory pool (3.5), except that the container picks the node size. The buffer learns the size and alignment when the first node is freed, and only reuses a node when **both** match.
- That is safe because a container has exactly one node type, so its size and alignment are fixed at compile time. A test checks this for every map type the book uses.
- One free list holds one kind of node, so each container has its **own** buffer.
- Nodes are packed at their exact size. Rounding them up to 64 bytes was simpler, but fewer nodes fit in the cache: replacing a random order in a book of 300,000 took 380 ns instead of 253 ns.
- It can't be cut into nodes up front, because the hash table also needs one large **bucket array** from the same buffer. The cursor hands that out first, then cuts nodes after it.
- An old bucket array is too big to be a node and is never reused. `reserve()` makes sure there is only ever one (10.5).
- Empty price levels are erased from the map (12.5), so their nodes are reused too. What counts is how many prices are in use **at once**, not how many were ever used.

### 10.4 Sizing the buffers
The code budgets **128 bytes per node**. Measured on this Mac:

| Container | Actual node | Contents |
|---|---|---|
| `map<Price, Level*>` | 48 bytes | 3 pointers (parent, left, right), colour, key, value |
| `unordered_map<OrderId, OrderRecord>` | 40 bytes | 1 pointer (next), cached hash, key, value |

- ⚠ Only tree nodes have three pointers. Hash nodes have one.
- The hash table also needs a separate **bucket array**, which is why `ORDER_INDEX_BYTES` adds 16 bytes per entry.
- The order index has room for every live order **and** every finished ID we still remember (`ORDER_INDEX_ENTRIES`, 9.5).
- Node sizes differ between standard libraries, so the generous margin is deliberate.

### 10.5 `reserve()` prevents a rehash
```cpp
orders_.reserve(ORDER_INDEX_ENTRIES);
```
- When a hash table gets too full, it allocates a bigger bucket array and relinks every element. With a million orders, that's a huge latency spike at a random moment.
- `reserve()` allocates the full bucket array at startup (8 MB for a million orders).
- It matters twice here: every rehash would also waste the old array for good (10.3).
- ⚠ It doesn't remove all allocation. Each insert still allocates a **node**, but from the preallocated buffer.

### 10.6 Member order is part of the design
```cpp
core::RecyclingBuffer bid_index_buffer_;  // declared first
BidMap bids_;                             // declared after
```
- C++ constructs members in **declaration order** and destroys them in **reverse**.
- The maps use the buffers, so the buffers must be built first and destroyed last. Swapping the declarations would leave the maps using memory that isn't there.
- The same applies inside `RecyclingBuffer`: `storage_` comes before `cursor_`, which points into it.

### 10.7 Non-copyable and non-movable
- Each map holds a pointer to a buffer **inside the same `OrderBook`**. If the book moved, those pointers would still refer to the old location.
- Same idea as the memory pool (3.7), and deleting the operations turns the mistake into a compile error.

### 10.8 The total cost: about 290 MB per book

| Part | Default capacity | Memory |
|---|---|---|
| Order index | 1,000,000 live + 65,536 finished | 153 MB |
| Order pool | 1,000,000 × 96 bytes | 96 MB |
| Event storage | 262,144 × 72 bytes | 19 MB |
| Stop indexes | 2 × 65,536 | 17 MB |
| Level indexes | 2 × 10,000 | 2.6 MB |
| Finished ID ring buffer | 65,536 × 8 bytes | 0.5 MB |

- Each `OrderBook` handles **one symbol**, so ten symbols at these defaults need about 2.9 GB.
- The capacities are template parameters, so a quiet symbol can use a smaller book.

---

## 11. Adding an order (`add_order()`)

### 11.1 Events are returned as a `std::span`
```cpp
std::span<const Event> add_order(...);
```
- One call can produce several events (accepted, some trades, filled). They're written to an array allocated at startup.
- `reset_events()` sets the count back to 0 at the start of every call, so the caller sees only **this call's** events. Nothing is freed or cleared, so it costs one write.
- `std::span` is a pointer plus a length: returning it **copies no events and allocates nothing**.
- ⚠ It's **non-owning**, like `std::string_view` (2.5). The next `add_order()` overwrites the same array, so read or copy the events before calling again.

### 11.2 Constructing the order in the pool
```cpp
order = std::construct_at(order, Order{ .id = order_id, .side = side, ... });
```
- `allocate()` returns raw memory. `std::construct_at` starts the lifetime of a real `Order` there (3.11) without allocating.
- **Designated initialisers** (`.id = ...`, C++20) name each field, so two quantities can't be swapped by accident. They must follow the struct's declaration order, so reordering `Order` (5.5) means updating this code too.

### 11.3 The timestamp is passed in
- `add_order()` never reads a clock. The caller supplies the time.
- The result therefore depends only on the inputs, so a replay with the same timestamps gives the same output (7.2). It also makes testing easy.

### 11.4 One shared path for every incoming order
- An order can start matching in three ways: it's **new**, it's a **stop that just triggered**, or it was **modified**.
- All three go through `execute_inbound_order()`, so the matching rules exist **once**. With three copies, a fix to one could easily miss the others.

### 11.5 Overflow-safe liquidity sum
```cpp
std::uint64_t available = 0;   // the sum is 64-bit, although Quantity is 32-bit
return static_cast<core::Quantity>(std::min<std::uint64_t>(available, max_quantity));
```
- One order's quantity fits in 32 bits, but the **sum of many orders** may not. Unsigned overflow wraps silently, so a very deep book could look almost empty. That is why the totals on each level (`total_quantity`, `hidden_quantity`) and in `PriceLevelView` are 64-bit too.
- Adding in 64 bits and then **clamping** to the 32-bit maximum avoids that. Clamping is safe here because no single order can ask for more than that maximum.
- **Hidden iceberg quantity counts:** each level adds `total_quantity + hidden_quantity`. Matching refills an iceberg and keeps trading with it, so a fill-or-kill that needs the hidden part really can fill.
- ⚠ **This leaks a little:** a fill-or-kill that fills for more than the visible size shows that an iceberg is there. Any order large enough reveals the same thing by trading.

### 11.6 Running out of event space aborts
```cpp
if (event_count_ >= EventCapacity) [[unlikely]] { std::abort(); }
```
- The alternative is dropping events. A dropped `Trade` means the book changed but nobody was told, so client positions and the audit log would be wrong.
- **Stopping loudly beats continuing with corrupt records**, especially since a crashed engine can be recovered from its log (8.1).
- Compare pool exhaustion (3.10), which only rejects one order: nothing has changed at that point, so it's safe to carry on.
- A full **level** pool also affects only one order. `insert_order()` returns `false` and the order is cancelled, like an IOC that can't rest. It has never traded at that point: an order that trades and still has quantity left has emptied at least one level, so there is room for it.

---

## 12. Matching logic (`order_book.h`: add, cancel, modify)

### 12.1 One lifecycle for every incoming order
Every order that can trade goes through `execute_inbound_order()`: a new order, a triggered stop, or the replacement created by a modify (11.4). The steps are always the same:

```
accept ──→ stop order? ──yes──→ park it in the stop map, done
             │ no
             ▼
           match against the opposite side
             │
             ▼
    fully filled? ──yes──→ retire as FILLED
             │ no
             ▼
    allowed to rest? ──yes──→ add to its price level (OrderRested)
             │ no
             ▼
    cancel the remainder (OrderCancelled)
```

- **Which orders may rest** is decided by `allows_resting()`:

| Rests on the book | Never rests: leftover quantity is cancelled |
|---|---|
| `LIMIT`, `GTC`, `ICEBERG`, `POST_ONLY`, `STOP_LIMIT` (after triggering, as a limit) | `MARKET`, `IOC`, `FOK` |

- `MARKET` and `IOC` take whatever they can get **immediately**. Leaving the rest on the book would turn them into a different order type.
- `FOK` was already checked for enough liquidity before matching (validation), so in practice it either fills completely or was rejected.
- The `emit_accept_event` flag keeps a triggered stop from being "accepted" twice. It was already accepted when it was parked.

### 12.2 Matching walks the book from the best price inwards
```
match()                     → is the best opposite price even reachable?
 └ match_against_levels()   → walk levels best → worst, stop at the first unmarketable price
    │                          within a level, take orders from the head (oldest first)
    └ execute_trade_slice() → trade min(aggressor qty, passive visible qty)
```
- **Price priority** comes from the map's sort order (9.1): the walk starts at `begin()`, the best price.
- **Time priority** comes from the level's FIFO list (6.1): within a price, the head trades first.
- The walk stops as soon as `is_marketable()` says no: a buy only trades at asks **at or below** its limit, a sell only at bids **at or above** its limit. A `MARKET` order is marketable at any price.
- **The loop starts from `begin()` again for every trade** instead of keeping an iterator or a `Level*`. Filling the last order erases its level (12.5), so a kept iterator would be invalid, and a kept pointer would point at a slot that's already back in the pool (3.12). `begin()` is O(1), so asking again costs almost nothing.

### 12.3 The resting order sets the trade price
```cpp
const core::Price trade_price = passive.price;
```
- A trade always happens at the **passive** (resting) order's price, never the aggressor's limit.
- Example: asks rest at $10.00 and a buy limit at $10.05 arrives. It trades at **$10.00**. The buyer was willing to pay more but gets the better price (**price improvement**).
- This is the standard exchange rule: the resting order published its price first, so that's the price on offer.

### 12.4 Icebergs lose time priority when they refresh
When an iceberg's visible slice is used up but hidden quantity remains, `replenish_iceberg()`:
1. removes the order from its level,
2. moves up to `peak_quantity` from hidden into visible,
3. gives it a **new timestamp** and adds it back at the **tail** of the level,
4. emits `OrderRested` for the new slice.

Why the back of the queue: each refresh behaves like a brand-new order of that size. If icebergs kept their place, a huge hidden order would sit permanently at the front of the queue, and other traders who showed their full size would never get filled first. Hiding size is allowed, but it **costs priority**.

### 12.5 Empty price levels are erased
When the last order leaves a level, `erase_level()`:
- erases the price from the map,
- returns the `Level` object to the **level pool** (3.5).

So the map only holds prices that have orders, and its first entry is always the best price.

**This used to be different.** Empty levels stayed in the map with a `nullptr` value:
- It started as a way to save memory: the first version used a monotonic buffer, which never reused a freed node. `RecyclingBuffer` (10.3) removed that reason.
- Iterators stayed valid while matching, because the tree never changed.
- The price was speed. Every search for the best price had to skip the empty entries one by one, so the book got slower as the market moved. A side also ran out of room after about 26,000 different prices.

[Experiment 1](experiments/01-empty-price-levels.md) measured that slowdown and led to this change.

The trade-off now:
- A price that keeps emptying and filling again is erased and inserted every time, instead of its entry being reused.
- Erasing makes iterators to that entry invalid, so the matching loop can't hold on to one (12.2).

### 12.6 Keeping the best price current
- **On insert:** `insert_order()` compares the new level with the cached best and replaces it if it's better. That's O(1).
- **When a level empties:** `retire_order()` notes whether the emptied level **was** the best. Only then does `refresh_best_level()` take the first entry of the map, which is always the best price. That's O(1).
- **During matching:** passive orders are retired with `refresh_best = false`, and the best level is refreshed **once, after the whole sweep** (`match_against_levels()`). Nothing reads the cached best price during the sweep, so refreshing it earlier would be wasted work.

### 12.7 Stop orders: parked until the price reaches them
- A stop order doesn't rest at a price level, because it isn't live yet. `park_stop_order()` stores it in `stop_buys_` or `stop_sells_`, keyed by trigger price (9.3).
- `trigger_stop_orders()` compares the first stop on each side with `last_trade_price_`:

| Stop side | Triggers when | Next one to check |
|---|---|---|
| Buy stop | last price has **risen** to the trigger or above | `begin()` of `stop_buys_`, the **lowest** trigger |
| Sell stop | last price has **fallen** to the trigger or below | `begin()` of `stop_sells_`, the **highest** trigger |

- **Highest sell stop first:** if the price gaps from 100 to 90, it passed a stop at 98 before one at 95, so the 98 sells first and gets the better price.
- **When:** `add_order()` and `modify_order()` check stops **after the incoming order has completely finished**: swept, then filled, rested or cancelled. This matters for two reasons:
  - **The book must never be crossed.** Someone buys 20 at 100, 5 are for sale, and a stop-limit sell at 100 is waiting. If the stop fired before the remaining 15 rested, it would find no buyer and rest at 100, leaving a bid and an ask at the same price. Fired afterwards, it sells into those 15.
  - **The order that caused the trades keeps its priority:**
    - Example: 5 shares rest at 100 and 5 at 101, and a buy stop waits at 100. Someone buys 10 at a limit of 101. They must get **all 10**. If stops were checked after each level, the stop would trigger once the 100 level traded and take the 5 at 101 first, leaving the original buyer with only 5.
    - The incoming order was already being matched when the stop's trigger price was reached. Letting the stop cut in would reward an order that arrived later.
- Each side holds at most `StopCapacity` waiting stops. The next one is rejected with `STOP_BOOK_FULL`, before it takes a slot in the order pool.
- On triggering, `activate_stop_order()` converts it: `STOP` becomes `MARKET`, `STOP_LIMIT` becomes `LIMIT`. Then it goes through the normal lifecycle (12.1).
- **Cascades:** a triggered stop can trade, which changes the last price, which can trigger more stops. The loop fires **one stop at a time**, lets it finish, then looks again until no stop is ready. Because it's a loop and not a function calling itself, a cascade of 60,000 stops uses no extra stack. This is how real markets get stop-loss cascades, where a falling price sets off a chain of sell stops.
- **A policy choice:** if buy and sell stops are both ready, buy stops go first. That order is a decision, not a market standard. What matters is that it's fixed, so a replay gives the same result (7.2).
- **A stop that arrives late:** if the last price is already past its trigger when it arrives, it fires at once.
- Stops can't be modified (`INVALID_MODIFICATION`). That keeps the stop maps simple: an entry never has to move to another trigger price.

### 12.8 Cancel
```
find_active_order(id) ──not found──→ reject: ORDER_NOT_FOUND or ORDER_NOT_ACTIVE (9.5)
        │
        ▼
emit OrderCancelled ──→ retire_order(CANCELLED)
```
`retire_order()` is the single exit path for every order, whether filled or cancelled:
1. remove it from its price level, or from the stop map if it was a parked stop,
2. erase the level if it's now empty (12.5),
3. record the final status in `orders_` with a `nullptr` order pointer, so the ID stays known (9.5),
4. return the slot to the order pool,
5. refresh the best price if the best level just disappeared (12.6).

A single exit path means every terminal state cleans up the same way, so there's no forgotten pointer or leaked slot.

### 12.9 Modify: reduce in place, otherwise cancel and replace

| Change | What happens | Keeps time priority? |
|---|---|---|
| Same price, **smaller** quantity | `reduce_order_quantity()` edits the order in place | **yes** |
| Same price, same quantity | nothing | yes |
| **Different price**, or **larger** quantity | cancel the old order, create a new one with the same ID and send it through the lifecycle | **no**, back of the queue |

Why only reductions keep their place:
- **Reducing** only gives up a claim on liquidity. Nobody else in the queue is worse off.
- **Increasing** size while keeping your place would let you reserve the front of the queue with a small order, then make it huge once you see demand. That's unfair to everyone who queued behind you, so more size means queuing again.
- A **new price** means a different level entirely, so the order must join that level's queue at the back.

Details:
- A replacement can **trade immediately** if its new price crosses the spread. It runs through matching like any new order.
- **Except a post-only order.** If its new price would trade, the modify is rejected with `POST_ONLY_WOULD_CROSS`. Post-only is a promise never to take liquidity (and never to pay the taker fee), so it has to hold after a modify too.
- **Every check runs before the old order is cancelled**, so a rejected modify leaves the original order and its place in the queue untouched. A price of 0 or below is rejected the same way as on a new order.
- For an iceberg, a reduction comes out of the **hidden** quantity first, so the visible slice (and its place) is preserved as long as possible.
- `OrderReduced` is emitted for **every** reduction, even one that only touches hidden size. The owner asked for a change and must be told it happened.
- It carries two numbers: `new_quantity` is everything left (for the owner), `display_quantity` is the visible part. Market data must publish only `display_quantity`, otherwise it gives away the iceberg.

---

## 13. Symbol routing (`src/matching/matching_engine.h`)

### 13.1 One request type for every action
```cpp
enum class RequestAction : std::uint8_t { ADD, CANCEL, MODIFY };
struct InboundOrder { RequestAction action; core::Symbol symbol; core::OrderId order_id; ... };
```
- Add, cancel and modify all arrive as the same fixed-size, trivially copyable struct. Fields an action doesn't need are left at 0.
- That's what lets requests travel through an **SPSC queue** (4.1) from the network thread to the engine thread by plain copying.
- `process_order()` uses a `switch` on `action` to call the right `OrderBook` method. That's one predictable branch and no virtual dispatch (5.4).

### 13.2 One order book per symbol
```cpp
std::map<core::Symbol, std::unique_ptr<Book>, core::SymbolLess> books_;
```
- Each symbol has its own completely independent book, with its own maps, pools and event storage. Orders for AAPL can never interact with orders for MSFT.
- **`std::unique_ptr<Book>`, not `Book` by value:**
  - a book is huge (about 290 MB at default capacities, 10.8), and each one gets its own heap allocation,
  - `OrderBook` is deliberately non-movable (10.7), and a pointer means the map never needs to move it,
  - the book's address never changes, so pointers into it stay valid.
- **`std::map` with `SymbolLess`** rather than a hash map: an exchange has relatively few symbols, so O(log S) lookup is cheap. Iteration order is always the same (alphabetical), which keeps anything that walks all books deterministic (7.2).

### 13.3 Create books at startup, not on the hot path
```cpp
void prepare_symbol(std::span<const core::Symbol> symbols);
```
- Creating a book allocates and zero-fills hundreds of megabytes. That's far too slow to happen while orders are waiting.
- `prepare_symbol()` creates a book for every listed symbol **before trading starts**, so the first order for a symbol finds its book ready.
- It's the **only** place a book is created. `process_order()` looks the symbol up, and if there's no book it returns a single `OrderRejected` with `UNKNOWN_SYMBOL`. A typo such as `AAPLL` costs one lookup instead of a 290 MB allocation on the hot path.
- That event doesn't come from a book, so it has no per-book sequence number and carries **0** (2.2). The engine keeps it in its own small buffer, valid until the next call like any other result (11.1).

### 13.4 Read-only access
- `find_book()` is `const` and returns a pointer, or `nullptr` for an unknown symbol. Code that only *looks* at a book (market data, tests) can't modify it and can't accidentally create one.
- The book's own views are `best_bid()`, `best_ask()`, `live_orders()`, `live_levels()` and `copy_levels()`. The first two return a pointer into the pool, so don't keep it past the next order. `copy_levels()` copies the visible depth and has no such limit.

---

## 14. The multi-worker pipeline (`src/pipeline/`)

The [UML guide](Order%20Book%20Matching%20Engine%20-%20UML%20Diagrams.md) (section 4) shows how the pipeline works step by step. This section is about **why** it's built that way.

```
caller's thread          one thread per worker              one thread
Dispatcher  ─ SPSC ─→  Worker + own MatchingEngine  ─ SPSC ─→  Aggregator ─→ Output
```

### 14.1 Split the work by symbol
- Orders for one symbol depend on each other: a cancel must come after its add, and price-time priority only means something if orders arrive in sequence. Two threads can't share a book without locks.
- Orders for **different** symbols never affect each other (13.2). So the symbol is the natural place to cut.
- Each worker has its **own** engine with its **own** books. No other thread touches them while the pipeline runs, so the engine code didn't change at all and still has no locks.
- **The price:** one symbol can never use more than one worker. With a single symbol, 4 workers reach only 0.42x the speed of the bare engine (15.9).

### 14.2 Symbols are dealt out at startup
```cpp
workers_.try_emplace(key(symbol), workers_.size() % worker_count);
```
- The first symbol goes to worker 0, the second to worker 1, and so on, like dealing cards.
- **Why not hash the symbol?** It would be shorter, but with a handful of symbols a hash can easily put most of them on one worker. Dealing them out always gives every worker about the same number.
- **The assignment never changes.** A book lives inside one worker, so moving a symbol would mean moving a 290 MB book while orders are waiting.
- ⚠ An equal number of *symbols* isn't an equal amount of *work*. If one symbol is very busy, so is its worker. The `hot` input in the benchmark shows what that costs.
- An unknown symbol goes to worker 0, whose engine rejects it (13.3). The sender always gets an answer.

### 14.3 The dispatcher runs on the caller's thread
- `dispatch()` only numbers the order, looks up the worker and pushes one message. A thread of its own would need another queue in front of it, and every queue adds latency.
- The rule that follows: only the thread that created the pipeline may call `dispatch()` and `stop()`. Otherwise the inbound queues would have two producers, and an SPSC queue allows only one (4.1).

### 14.4 Two queues per worker instead of one shared queue
- A single queue that all workers write their results into would need several producers. That means compare-and-swap loops, with the workers fighting over one cursor.
- With one outbound queue per worker, every queue keeps exactly one producer and one consumer, so the simple SPSC queue is enough everywhere.
- The aggregator pays for it: it has to look at every queue in turn.

### 14.5 Events are copied into the queue
- `process_order()` returns a `std::span` into the engine's own buffer, and the next order overwrites that buffer (11.1). Sending the span to another thread would let the aggregator read events while they are being overwritten.
- So the worker copies each event into an `OutboundMessage` (104 bytes, less than one 128-byte cache line). After that, both threads are independent.

### 14.6 Marking the end of an order
- One order can cause no events at all or thousands, so the aggregator can't know by itself when an order is complete.
- Each message carries an `OutboundKind`: `EVENT`, `LAST_EVENT`, `NO_EVENTS` or `WORKER_FINISHED`.
- **Why not send a separate "done" message after every order?** That would be one more queue operation for every order. Marking the last event costs nothing extra.

### 14.7 The aggregator gives out the global sequence number
- Each book already numbers its own events (2.2). But "event 50 of AAPL" and "event 50 of MSFT" say nothing about each other, and anyone reading the whole stream needs one order for everything.
- Only one thread can hand out such a number without atomics, and the aggregator is the one place where all events come together.
- It takes **one whole order** from a worker before it moves on to the next. The events of one order stay together, and a busy worker can't keep the others waiting forever.
- ⚠ **What it doesn't promise:** orders on different workers may come out in a different order than they went in, and that can differ from run to run. Putting them back in input order would mean waiting for the slowest worker every time. The `message_number` is still there for anyone who needs the original order.

### 14.8 A full queue means waiting, never dropping
- An exchange can't lose an order or a fill. If a queue is full, the sender waits until there is room. A slow stage therefore slows down the stage before it (**backpressure**), all the way back to the caller.
- `dispatcher_waits()` and `worker_waits()` count how many messages found a full queue, which shows where the slow stage is. They are plain integers, because making them atomic would cost time on every wait. The rule instead: read them after `stop()`, or while the pipeline is empty.

### 14.9 Spin instead of sleep
- A waiting thread keeps checking its queue in a loop (`core::spin_pause()`). Putting a thread to sleep and waking it again takes microseconds, which is longer than handling many orders.
- **The price:** every pipeline thread keeps a core busy, even when there is nothing to do. N workers need N + 2 cores, so the number of fast cores limits the number of workers.
- macOS can't tie a thread to a core. `core::prefer_fast_core()` asks for the highest priority class, which is a request and not a guarantee.

### 14.10 Stopping without losing an order
- The stop signal is a **message in the queue**, not a flag on the side. It waits behind the last order, so a worker has handled every order before it sees the stop.
- Each worker then sends `WORKER_FINISHED`, and the aggregator returns once it has one from every worker. Only then does `stop()` return.
- With a separate `stop` flag, a worker could see the flag while orders are still in its queue.

### 14.11 Everything is allocated in the constructor
- Engines, books, queues and threads are all created at startup. After that the pipeline doesn't touch the heap, following the guiding principle (0). A test counts allocations while 100,000 orders go through and expects zero.
- The lists of lanes and queues are `std::array`s with room for 16 workers. A `std::vector` would work too, but a fixed array makes it impossible to allocate by accident later.
- The dispatcher and the aggregator update their own counters on different threads, so each gets its own cache line with `alignas(128)`. This is the same false sharing problem as with the queue cursors (4.3).

### 14.12 Engine, queue and output are template parameters
- The compiler knows the exact types, so calls can be inlined and there is no vtable (5.4).
- It also makes testing easier: tests use small books, queues with 2 slots that are almost always full, and an `Output` that records everything. The benchmark uses an `Output` that reads the clock, so nobody else pays for that.

---

## 15. Benchmarking and verification

### 15.1 A small harness of our own
The first plan was Google Benchmark. A harness of our own (`bench/`) does four things this project needs:
- it checks that the answers are right before it times anything
- it reports percentiles of single orders, not only an average per call
- it sends orders on a fixed schedule (15.5)
- it saves the commit, the compiler flags and a hash of the input with every result, so two results are only compared if they measured the same thing

### 15.2 Right answers first
- A fast wrong answer is worthless. Before timing, the benchmark compares every event with `support/reference_book.h`: a second order book that is written to be simple instead of fast.
- If a single event differs, nothing is timed.
- While timing, only the number of events is checked. Comparing every event would be measured too.

### 15.3 Two ways to time the engine
One tick of the Mac's clock is 41.67 ns, about as long as one whole order takes. So there are two measurements:

| | How | Good for |
|---|---|---|
| Typical cost | time a block of 1,000 messages and divide | a precise typical time |
| Slow cases | time every message on its own | p99, p99.9 and the worst case. A slow message can't hide in an average |

### 15.4 Medians, rounds and shuffling
- Every number is the **median** of 15 rounds. One interrupted round can pull an average up, but not a median.
- The range next to it runs from the 4th to the 12th of the 15 values. If the rounds are independent, that contains the true median about 96% of the time.
- One round measures everything once. If the Mac slows down for a minute, all setups suffer instead of one looking bad.
- The pipeline benchmark also **shuffles** the setups in every round, so none of them always runs first. The seed is fixed, so every run uses the same shuffles.

### 15.5 Latency starts when an order was due
```
latency = time in order_done() − due_time
```
- Orders follow a fixed schedule: at 1 million per second, order 5 is due 5 µs after the start, whatever happened before it.
- **Example:** order 5 takes 500 µs instead of 0.5 µs. Order 6 can only start about 499 µs late. If its clock started when it was really sent, it would look fast. Measured from its due time, it is slow too, which is what its sender would notice.
- Leaving that waiting time out is called **coordinated omission**. It makes the slow cases look much better than they are.
- The bare engine runs on the same schedule, otherwise the comparison wouldn't be fair.

### 15.6 When a number means nothing
- If orders arrive faster than they can be handled, the queue grows for as long as the test runs. The latency then only shows how long the test was.
- A round **keeps up** if its last order is done at most 0.2% + 100 µs behind schedule.

| Rounds that kept up | The report shows |
|---|---|
| 14 or 15 | the numbers |
| 8 to 13 | `unstable 11/15` |
| 7 or fewer | `overloaded` |

### 15.7 A fair comparison
- The bare engine and the pipeline get exactly the same orders.
- There are three inputs: `balanced` (8 equally busy symbols), `hot` (one gets half of all orders) and `single` (one symbol). Showing only the first would hide where the pipeline loses.
- ⚠ **Not all of the gain comes from working in parallel.** With 4 workers each engine has 2 books instead of 8, and those fit better in its cache. The bare engine takes 138 ns per order with all 8 symbols, but only 58 ns with the 2 symbols of one worker. The report prints both.
- About 95% of the orders in the simulated market are cancelled. The sources for that are in `bench/scenarios.h`, together with the parts that are our own choice.

### 15.8 Official and trial runs
- `bench/run.sh` builds, runs all tests and then both benchmarks. It works in any conditions, but only calls a run **official** on mains power, with Low Power Mode off, everything committed and 15 rounds.
- Otherwise the report says why not, so a number measured on battery can't be quoted by mistake.

### 15.9 What the official run showed
Apple M4 Pro, 31 December 2026. The [full report](docs/official-2026-12-31-0326.txt) has every number.

| | Bare engine | 4 workers |
|---|---|---|
| Maximum throughput, `balanced` | 7.3 M orders/s | 19.2 M orders/s (2.65x) |
| Maximum throughput, `hot` | 8.6 M orders/s | 12.6 M orders/s (1.45x) |
| Maximum throughput, `single` | 20.2 M orders/s | 8.2 M orders/s (0.41x) |
| Typical / p99 at 1 M orders/s | 125 / 708 ns | 417 / 958 ns |
| Typical / p99 at 6 M orders/s | 250 / 5,708 ns | 417 / 917 ns |
| Typical / p99 at 10 M orders/s | overloaded | 458 / 1,208 ns |

- **Passing messages was the main limit with 4 workers.** Changing only the queue (4.10) raised `balanced` from [10.9 M](docs/official-2026-12-30.txt) to [19.7 M orders/s](docs/official-2026-12-31.txt).
- **There is still room.** One worker's share takes 58 ns per order, so four in parallel could reach about 15 ns. The pipeline takes 52 ns.
- **Known weak points:**
  - In the latency runs, the bare engine's single thread also waits for the schedule and reads the clock. In the pipeline, other threads do that.
  - Close to a setup's limit, p99 jumps around because of stalls of up to a few milliseconds. They come at a different place in every run, so macOS pausing a thread is the likely cause.
  - With 2 workers, p99 is higher than with 1 or 4 workers at most rates. The cause is unknown.
- The reports and screenshots show older commit IDs. The git history was cleaned up afterwards, which changed the IDs but not the code:

| Official report | Commit it shows | Same code today |
|---|---|---|
| 30 December | `ca5b5e7` | `df4fb67` |
| 31 December, experiment 2 | `d5dc15c` | `c13a6a6` |
| 31 December, experiment 3 | `86b39ce` | `65facc9` |

### 15.10 How correctness is tested

| Method | What it catches |
|---|---|
| Unit tests | one rule at a time, for example that an iceberg goes to the back of the queue |
| Random testing | 400,000 random requests, some wrong on purpose, compared with the reference book after every request |
| Pipeline tests | the same comparison with 1, 2, 4 and 8 workers. Orders may overtake each other, so the tests check what must hold in **every** possible order |
| Address and undefined behaviour sanitizers | reads after free, overflows |
| Thread sanitizer | data races, also ones that happened to cause no wrong answer |
| Allocation test | replaces `operator new` and expects no calls while orders go through |
| Tests of the benchmark | a fake clock and a fake engine with a known speed, so the right result is known in advance |

- The sanitizer builds keep `assert` switched on. CMake's `RelWithDebInfo` turns it off by default.
- ⚠ Threaded tests can pass by luck. One test failed in about 1 of 5 runs in the release build but had looked fine before, so threaded tests are repeated many times after a change.

---

## Appendix: Quick reference

| Keyword | Meaning |
|---|---|
| `sizeof(T)` | bytes T occupies, including padding |
| `alignof(T)` | T must start at an address divisible by this number (from its largest field, not its size) |
| `alignas(N)` | require a stronger alignment, N a power of two; rounds `sizeof` up to a multiple of N |
| trivially copyable | can be copied with `memcpy`; required for queues and network messages |
| cache line | the unit the CPU moves between memory and cache: 128 B on Apple Silicon, 64 B on x86 |
| line straddle / split | an object or a single value spans two cache lines, costing two accesses instead of one |
| false sharing | two threads write different data in the same cache line, so the cores keep stealing it from each other |
| true sharing | two threads really use the same data, so its cache line has to move between their cores. Only using it less often helps |
| `[[likely]]` / `[[unlikely]]` | branch hint that mainly affects code layout |
| `memory_order_release` / `acquire` | publish data on one thread / safely observe it on another |
| `memory_order_relaxed` | atomic (no torn reads) but no ordering; safe for a cursor only this thread writes |
| happens-before | the guarantee a release store + acquire load creates: everything before the release is visible after the acquire |
| data race | unsynchronised concurrent access with at least one write; undefined behaviour in C++ |
| vtable / vptr | per-class table of virtual function pointers / hidden per-object pointer to it |
| standard layout | no virtual functions or hidden members; layout is exactly the declared fields plus padding |
| intrusive list | the links live inside the element itself, so no separate node allocations |
| logical clock | a counter giving a deterministic order of events |
| monotonic clock | `steady_clock`: never goes backwards, for measuring elapsed time |
| event sourcing | keeping a log of everything that happened, so state can be rebuilt and audited |
| tagged union | a union plus a field saying which member is active; reading the wrong one is undefined behaviour |
| PMR | `std::pmr`: lets standard containers allocate from a memory resource you supply |
| monotonic buffer | allocates by moving a pointer; freed memory is never reused |
| recycling buffer | like a monotonic buffer, but freed nodes go on a free list and are reused |
| rehash | a hash table growing its bucket array and relinking every element; avoided with `reserve()` |
| `std::span` | non-owning view of an array (pointer + length); valid only while the array's contents are |
| price improvement | the aggressor trades at the resting order's better price, not its own limit |
| aggressor / passive | the incoming order that trades / the resting order it trades against |
| stop cascade | triggered stops trade, move the price and trigger more stops |
| cancel/replace | modify by cancelling and re-entering the order; it loses its place in the queue |
| backpressure | a slow stage makes the stage before it wait, instead of losing data |
| spinning | checking again and again in a loop instead of sleeping; fast to react, but keeps a core busy |
| p99 | 99% of the values are this small or smaller, so 1 in 100 is slower |
| throughput / latency | how many orders per second / how long one order takes |
| coordinated omission | leaving out the time an order waited behind a slow one, which hides the slow cases |
