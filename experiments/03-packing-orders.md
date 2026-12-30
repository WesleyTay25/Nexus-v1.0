# Experiment 3: Packing orders closer together

## Summary

Every order used to take 128 bytes, although its fields only need 96. I suspected that large books would get faster if more orders fit in the cache, so I packed them without gaps. Large books did get faster, but only by about 5 to 6%. Another scenario improved by up to 12%, and I almost credited that to the cache as well. A control version showed that this gain had nothing to do with the packing. I kept the change for the part I can explain: a small gain on large books, and 25% less memory for orders.

## 1. The suspicion

The engine gets slower as the book grows. Cancelling an order and adding a new one takes 49 ns with 1,000 live orders, but 204 ns with 300,000. Most of that is probably the cost of reaching memory: on this machine, main memory takes 122 ns and the L2 cache 7 ns.

A cancel touches the order itself, and also the orders before and after it at the same price. In a large book, each of them can be a trip to main memory.

The fields of an `Order` need 96 bytes. But `alignas(64)` rounded that up to 128, and the memory pool gave every order its own 128-byte cache line. So a quarter of the memory was empty:

| | Before | Packed |
|---|---|---|
| Space per order | 128 bytes | 96 bytes |
| 300,000 orders | 38 MB | 29 MB |

Neither fits in the 16 MB L2 cache, but with packed orders a larger part does.

**My suspicion:** packing orders closer together makes large books faster, because more of them fit in the cache.

**The catch:** with 96 bytes, half of the orders start in one cache line and end in the next. Reading one of those can take two trips instead of one. So the real question was which effect is stronger.

## 2. The test

| Scenario | Why it is useful here |
|---|---|
| `book` | Cancels a random order and adds a new one, with 1,000 to 300,000 live orders. Large books should improve, small ones shouldn't |
| `book-full` | The same, but the history of finished order IDs is full, so every cancel also has to forget the oldest ID |
| `market` and `mixed` | More realistic order flow, with about 10,000 live orders |

**Setup:** Apple M4 Pro, charger in, Low Power Mode off, 15 rounds. Both runs count as official.

**What counts as an improvement:** separate runs of the same code can differ by up to 6%. So I decided before measuring that anything smaller doesn't count without further proof.

## 3. The change

**1. `Order` no longer has `alignas(64)`,** so its size goes from 128 to 96 bytes.

**2. The memory pool can pack its slots.** It used to align every slot to 128 bytes. That is now a template parameter, and only the order pool changes it:

```cpp
core::MemoryPool<Order, OrderCapacity, alignof(Order)> order_pool_{};
```

## 4. The first result

![Engine benchmark before the change](images/03-before.png)

![Engine benchmark after the change](images/03-after.png)

| Live orders | `book`, before | `book`, after | Change | `book-full`, before | `book-full`, after | Change |
|---|---|---|---|---|---|---|
| 1,000 | 48.6 ns | 47.8 ns | −2% | 66.6 ns | 58.7 ns | **−12%** |
| 10,000 | 51.1 ns | 51.1 ns | 0% | 78.5 ns | 72.2 ns | **−8%** |
| 100,000 | 79.2 ns | 76.1 ns | −4% | 115.2 ns | 104.0 ns | **−10%** |
| 300,000 | 204.1 ns | 194.2 ns | −5% | 238.7 ns | 228.3 ns | −4% |

`market` and `mixed` stayed the same.

**`book-full` improved in the wrong place.** The largest gain was with only 1,000 orders. Those take only 128 KB and easily fit in the L2 cache, so denser memory shouldn't help them the most.

## 5. The control

My change did two things at once: it removed `alignas(64)`, **and** it moved the orders closer together. From the first result I couldn't tell which of the two helped. So I built a third version with only the first change:

| Version | `alignas(64)` | Distance between orders |
|---|---|---|
| Old | yes | 128 bytes |
| Control | no | 128 bytes |
| New | no | 96 bytes |

The control and the new version differ only in how closely the orders are packed. All three took turns in a random order, so a slow moment on the Mac couldn't favour one of them.

| Scenario | Old | Control | New | New against old | New against control |
|---|---|---|---|---|---|
| `book-1000` | 51.4 ns | 51.8 ns | 51.0 ns | −2% | −1% |
| `book-10000` | 55.8 ns | 56.7 ns | 56.3 ns | +2% | 0% |
| `book-100000` | 87.0 ns | 88.0 ns | 82.6 ns | −5% | **−6%** |
| `book-300000` | 216.3 ns | 218.8 ns | 208.7 ns | −6% | **−7%** |
| `book-full-1000` | 73.0 ns | 63.1 ns | 63.9 ns | **−12%** | +1% |
| `book-full-10000` | 86.0 ns | 75.0 ns | 80.5 ns | −6% | **+7%** |
| `book-full-100000` | 121.0 ns | 111.3 ns | 112.1 ns | −9% | 0% |

*Times are the middle of 26 short runs per version, or 12 for the first two rows. The percentages are the middle of the differences within each turn, so they can differ slightly from the times next to them. Short runs are slower than the official ones, so only compare them with each other.*

**Packing helps large books.** With 100,000 and 300,000 orders, the control is as slow as the old version and only the new one is faster. It beat the old version in 45 of 52 turns. It is a small gain, but it is real.

**Packing did not cause the gain in `book-full`.** The control has the same gaps between its orders as the old version, and is just as fast as the new one or faster. So that gain comes from removing `alignas(64)`, not from the cache.

**I don't know why removing `alignas(64)` helps there.** One possibility is that the compiler produces different code for a smaller `Order`. I haven't tested that.

**Packing also has a cost.** In `book-full-10000`, the new version is 7% slower than the control. That could be the orders that cross a cache line, but I haven't proven it.

## 6. Conclusion

**The suspicion was right, but the effect was small.** Packing orders makes large books about 5 to 6% faster. It does nothing for a book with 10,000 orders, so `market` and `mixed` didn't change.
