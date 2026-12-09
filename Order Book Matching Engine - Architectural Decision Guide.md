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
- **Reproducibility:** pin an exact version (`GIT_TAG v1.8.3`, never a branch), so every machine builds the same code.
- **No system installs:** nobody needs to `brew install` the right version of Google Benchmark or GoogleTest.
- **Offline rebuilds:** after the first fetch, set `FETCHCONTENT_FULLY_DISCONNECTED=ON` to build from the local copy without network access.

Dependency declarations live in `cmake/Dependencies.cmake` to keep the main `CMakeLists.txt` clean.

### 1.4 ➕ An INTERFACE library as a shared settings bundle
```cmake
add_library(Nexus_project INTERFACE)
```
- An `INTERFACE` library compiles nothing itself. It's a **bundle of settings** (include paths, C++ standard, warnings, flags).
- Every executable (`Nexus`, `terminal`, `liquidity`, benchmarks later) links to it with `target_link_libraries(... PRIVATE Nexus_project)` and inherits all those settings. You change a flag in one place.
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
cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -S . -B build
```
- Without `CMAKE_BUILD_TYPE`, CMake builds with **no optimisation**. Benchmarks would be meaningless.
- A typo such as `CMAKE_BUILT_TYPE` is **silently ignored**, with the same result.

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
| `SequenceNumber` | `uint64_t` | a global order for every state-changing event, needed for replay and determinism |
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
template <typename T, std::size_t N> class MemoryPool;
```
- `N` is a compile-time constant, so the compiler can treat it as a literal.
- Benefits: constant folding, loop unrolling, and replacing `% N` with `& (N - 1)`.
- ⚠ **Refinement:** the modulo-to-bitmask trick only works when **`N` is a power of two**, and only where the code uses modulo. The pool itself doesn't use modulo, so this benefit really belongs to the **SPSC ring buffer**. For the pool, the main gain is that sizes are fixed and checkable at compile time (`static_assert(N > 0)`).
- "Loops in parallel" is more precisely **vectorisation** (SIMD). The pool's only loop is in initialisation, which isn't on the hot path.

### 3.4 Cache-line-aligned slots
```cpp
struct alignas((alignof(T) > 128U) ? alignof(T) : 128U) Slot {
    std::array<std::byte, sizeof(T)> storage{};
};
```
How it works:
- `alignof(T)` is T's **alignment requirement** (1, 2, 4 or 8 for normal structs). It comes from T's fields, **not** its size.
- The expression is `max(alignof(T), 128)`. It's almost always 128, unless T was explicitly declared with a larger `alignas`.
- `sizeof(Slot)` is rounded up to a **multiple of the alignment**, so each slot starts on a cache line and no two slots share one.
- 128 is used because **Apple Silicon (M4 Pro) has 128-byte cache lines** (`sysctl hw.cachelinesize`). x86 uses 64.

| `sizeof(T)` | `sizeof(Slot)` | Cache lines per slot (128 B lines) |
|---|---|---|
| 24 | 128 | 1 |
| 128 | 128 | 1 |
| 130 | 256 | 2 |

What it buys:
- **No line straddling:** a slot never touches more lines than its size requires.
- **No false sharing:** two threads using neighbouring slots never fight over one line.

⚠ **Trade-off to be aware of:** the pool is single-threaded (3.9), so **false sharing can't happen inside it**, and the padding mostly wastes memory. A 24-byte `Order` uses 128 bytes per slot (81% padding), which means fewer orders fit in cache. It's a safe default, but packing tightly is often faster for single-threaded access. **Measure both** once the engine works. The bigger gain is shaping `Order` to fit a cache line exactly.

### 3.5 Free list: O(1) allocate and deallocate
- The free list is a singly linked list of unused slots.
- `allocate()` **pops** the head and `deallocate()` **pushes** onto the head. Both take a few instructions with no search.
- ➕ It's **LIFO**, which is a cache bonus: the slot you get back is the one most recently freed, so it's probably still **hot in cache**.
### 3.6 Intrusive free list: zero extra memory
- A free slot holds no object, so its own storage holds the `FreeNode* next` pointer. The list lives **inside** the free slots.
- A non-intrusive list (such as `std::list<Slot*>`) needs separate nodes, which means **extra memory and its own allocations**, defeating the purpose.
- This is why `static_assert(sizeof(T) >= sizeof(void*))` exists: the slot must be large enough to hold a pointer while free. (With 128-byte slots this always holds, but the assert documents the assumption.)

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

---

## 4. SPSC queue

---

## 5. Order book (to come)
*Fill in as you go through the video. Questions to answer:*
- What data structure holds price levels? (`std::map`, a flat sorted array, or an array indexed by price tick?) What's the trade-off in cache behaviour?
- How are orders queued within a level (FIFO for time priority)? Intrusive doubly linked list?
- How does cancel find an order in O(1)? (`OrderId` → pointer map)
- How is best bid/ask tracked?

## 6. Matching engine (to come)
*Questions to answer:*
- Price-time priority: how does an incoming order walk the opposite side?
- How does each `OrderType` (market, IOC, FOK, post-only, iceberg, stop) behave on match?
- What events are emitted (ack, fill, cancel, reject), and how do sequence numbers make it deterministic and replayable?

## 7. Benchmarking and verification (to come)
- Google Benchmark through FetchContent (section 1.3).
- Measure **percentiles** (p50, p99, p99.9), not just the mean.
- Always benchmark a **Release** build (1.7).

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
| `[[likely]]` / `[[unlikely]]` | branch hint that mainly affects code layout |
| `memory_order_release` / `acquire` | publish data on one thread / safely observe it on another |
