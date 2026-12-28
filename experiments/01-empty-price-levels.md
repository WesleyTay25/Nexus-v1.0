# Experiment 1: Removing empty price levels

## Summary

Nexus used to keep empty price levels in the book. It started as a way to save memory, but I suspected it would slow the engine down as the market moved. The benchmark confirmed it: after the price had moved through 10,000 levels, one add and cancel took 22.9 µs instead of 39 ns. Erasing empty levels brought that down to 41 ns, and the time no longer depends on how far the market has moved. The more realistic `mixed` order flow takes 21% less time per message, and I found no measurable slowdown elsewhere.

## 1. The suspicion

When the last order left a price level, Nexus used to keep that price in the map and only set its value to `nullptr`. I chose this for two reasons:

- **Memory.** The first version stored its map entries in a monotonic buffer, which never reuses freed memory. Erasing a price and adding it again later would have used up new memory every time, so keeping the entry was cheaper.
- **Simpler matching.** Erasing an entry while looping over the map makes the iterator pointing to it invalid. Setting the value to `nullptr` avoids that.

Later I replaced the monotonic buffer with a recycling buffer, which does reuse freed memory. That removed the main reason for keeping empty levels, and left me with the downside: to find the best price, the engine had to walk past every empty level in front of it.

**My suspicion:** keeping empty price levels makes the engine slower as the market moves. The more prices it has left behind, the longer every search for the best price takes.

A quick prototype pointed the same way, but I wanted proper measurements before changing the design. So I left the empty levels in on purpose and built the benchmark first.

## 2. The test

I wrote the `drift` scenario to test this suspicion. The market first moves through a number of prices and leaves them empty. The benchmark then times adding and cancelling one order at the best price. The number of live orders is the same every time, so only the number of empty levels changes.

I compared it with other scenarios:

| Scenario | Why it is useful here |
|---|---|
| `drift-0` | The same messages with no old prices. This is the baseline. |
| `book` | Changes the number of live orders instead of the number of empty levels |
| `sweep` | One order that empties many levels in one go |
| `bounce` | The price moves over the same few levels. Erasing levels could make this one slower. |

**Setup:** Apple M4 Pro, on battery with Low Power Mode off, 3 runs of 15 rounds each.


## 3. What the benchmark showed

![Benchmark before the change, run 1 of 3](images/01-before.png)

| Scenario | Run 1 | Run 2 | Run 3 | Median |
|---|---|---|---|---|
| `drift-0` | 39.2 ns | 39.1 ns | 39.5 ns | **39.2 ns** |
| `drift-100` | 183.4 ns | 183.9 ns | 184.3 ns | **183.9 ns** |
| `drift-1000` | 1,672.8 ns | 1,677.3 ns | 1,676.1 ns | **1,676.1 ns** |
| `drift-10000` | 22,882.9 ns | 23,418.3 ns | 22,754.6 ns | **22,882.9 ns** |
| `cascade-1` | 84.4 ns | 86.3 ns | 85.4 ns | **85.4 ns** |
| `cascade-10` | 466.7 ns | 474.8 ns | 475.8 ns | **474.8 ns** |
| `cascade-100` | 18,947.9 ns | 19,130.2 ns | 18,989.6 ns | **18,989.6 ns** |

**The suspicion held up.** With no old prices, an add and cancel takes 39.2 ns. With 10,000 old prices, it takes 22,882.9 ns, about 584 times longer. The time grows roughly in proportion to the number of old prices. Subtracting the 39.2 ns of normal work gives a small cost for each one:

| Old prices | Extra time per old price |
|---|---|
| 100 | 1.4 ns |
| 1,000 | 1.6 ns |
| 10,000 | 2.3 ns |

The cost per old price is not quite constant. A likely reason is the CPU cache: 10,000 map entries of 48 bytes take about 480 KB, which no longer fits in the 128 KB L1 cache. I have not tested this.

**`cascade` was slow too, which I did not design it to show.** I wrote it to measure a chain of stop orders, where each trade sets off the next stop. Each stop does the same work, so it should cost about the same. Instead, the cost per stop went from 47.5 ns in a chain of 10 to 189.9 ns in a chain of 100.

The same suspicion could explain this. Every stop in the chain is a separate order that uses up one price level. If each one has to walk past the levels emptied before it, then stop 1 passes 1 level, stop 2 passes 2, and stop 100 passes 100. That adds up to roughly n². `sweep` doesn't have this problem because it is a single order.

## 4. Confirming the cause

The timings fit the suspicion, but `drift` was built to show this effect, so I also looked for other explanations and for direct proof.

**Other explanations I ruled out:**
- **More live orders.** The number is the same in every `drift` row. `book` also barely changes between 1,000 and 10,000 live orders (48.3 ns and 50.3 ns).
- **Adding and cancelling in general.** `drift-0` sends the same kind of messages and takes only 39.2 ns.
- **Emptying a price level, by itself.** `sweep` empties up to 100 levels with one order, and its cost per level stays around 30 ns (28.5 ns for 10 levels, 31.5 ns for 100).

**The code responsible.** In commit `4226ba7`, `first_active_level` finds the next best price. It starts at the top of the map and skips the empty entries one at a time:

```cpp
for (const auto &[price, level] : levels){
    if (level != nullptr) { return level; }
}
```

The matching loop in `match_against_levels` in the same version also starts at the top of the map and skips empty entries.

**Proof 1: counting.** If the suspicion is right, the number of empty levels skipped should match the number of old prices. I added counters to a separate copy of the engine and ran the same benchmark inputs through it.

| Scenario | Empty levels skipped while finding the best price | Skipped while matching | Total per operation |
|---|---|---|---|
| `drift-0` | 1 | 0 | 1 |
| `drift-100` | 101 | 0 | 101 |
| `drift-1000` | 1,001 | 0 | 1,001 |
| `drift-10000` | 10,001 | 0 | 10,001 |
| `sweep-100` | 100 | 0 | 100 |
| `cascade-10` | 66 | 55 | 121 |
| `cascade-100` | 5,151 | 5,050 | 10,201 |

`drift` skips every old price, plus the one it has just emptied. `cascade-100` skips over 10,000 empty levels inside a single message, about 100 times more than `sweep-100`, although both use up about 100 levels. This is because a cascade pays twice for every stop: once while matching and once while finding the new best price.

**Proof 2: profiling.** Skipping levels only matters if that is where the time goes. I ran the scenarios in a loop and used the macOS `sample` tool, which checks about every millisecond which function is running.

| Scenario | Finding the best price | Matching loop | Everything else |
|---|---|---|---|
| `drift-1000` | 98% | 0% | 2% |
| `drift-10000` | over 99% | 0% | under 1% |
| `cascade-100` | 37% | 45% | 18% |

The matching loop does some useful work as well, so its share is not only empty levels.

**Conclusion:** the suspicion is confirmed. Empty price levels cause the slowdown in `drift`, and most of the slowdown in `cascade`.

They also affect more realistic order flow: `mixed` skips about 16 empty levels per message.

## 5. The fix

**The change:** reverse the original choice and erase a price level from the map as soon as it becomes empty. The map is sorted, so the best price is then always its first entry, and there is nothing to skip.

Erasing an entry also makes any iterator pointing to it invalid. The matching loop therefore can't step forward from a level it has just used up. It starts again from the first entry for every trade, which is always the best price left.

**Other options I considered:**

| Option | Why not |
|---|---|
| Keep the empty levels and clean them up now and then | Most messages would be fast, but the one that triggers the cleanup would pause. That makes the slowest cases worse. |
| Replace the map with an array that has one slot per price | Could be faster still, but it needs a fixed price range and is a much larger change. It would also be harder to tell which part of the change helped. |

**What this could make slower:** a price that keeps emptying and filling up again. Before the change, its map entry was reused. Now it is erased and inserted every time. `bounce-5` measures exactly this.

**What I expected before measuring:**
- Every `drift` row close to `drift-0`, about 39 ns
- The cost per stop in `cascade` no longer growing with the length of the chain
- `mixed` slightly faster
- `bounce-5` possibly slower

## 6. Results after the fix

![Benchmark after the change](images/01-after.png)

"Before" is the median of the three runs in section 3. "After" is one run of 15 rounds on the same machine, also on battery. The screenshot still shows commit `4226ba7` because the fix was not committed yet.

| Scenario | Before | After | Change |
|---|---|---|---|
| `drift-0` | 39.2 ns | 37.5 ns | −4% |
| `drift-100` | 183.9 ns | 39.1 ns | **4.7x faster** |
| `drift-1000` | 1,676.1 ns | 39.3 ns | **43x faster** |
| `drift-10000` | 22,882.9 ns | 40.8 ns | **560x faster** |

**`drift` is now flat.** An add and cancel takes about 40 ns, no matter how many prices the market has moved through. This matters more than the "560x", because that number depends on how many old prices I chose to test.

| Scenario | Before | After | Change |
|---|---|---|---|
| `cascade-1` | 85.4 ns | 69.9 ns | −18% |
| `cascade-10` | 474.8 ns | 391.5 ns | −18% |
| `cascade-100` | 18,989.6 ns | 4,276.0 ns | **4.4x faster** |

**`cascade` no longer gets more expensive per stop:**

| Stops in the chain | Per stop, before | Per stop, after |
|---|---|---|
| 10 | 47.5 ns | 39.1 ns |
| 100 | 189.9 ns | 42.8 ns |

**Other scenarios that use up price levels improved too:**

| Scenario | Before | After | Change |
|---|---|---|---|
| `sweep-100` | 3,147.9 ns | 2,534.4 ns | −19% |
| `market` | 44.4 ns | 41.7 ns | −6% |
| `mixed` | 63.8 ns | 50.1 ns | −21% |

The slow cases in `mixed` improved even more than the typical ones: its p99 went from 375 ns to 167 ns.

## 7. Conclusion

- **A design choice can outlive its reason.** Keeping empty levels made sense with the monotonic buffer. When I replaced that buffer, the reason disappeared but the choice stayed. I should look again at decisions that depend on something I have changed.
- **The same cause can show up in more than one place.** I expected the slowdown in `drift`. I didn't expect it in `cascade`, where a single message had to skip over 10,000 empty levels.
- **Simpler was also faster.** The fix removed every check for empty levels, and finding the best price went from a loop to reading the first entry.

**What this experiment does not show:**
- `drift` is a worst case that I built on purpose. In `market`, the gain is only 6%.
- Both order flows are generated, not recorded from a real exchange.
- Everything ran on one thread, on one laptop, on battery. The multi-core pipeline will be measured separately.
- The report says "NOT OFFICIAL" because the laptop was on battery and this log was not committed yet. The engine code was unchanged. I kept the conditions the same for every run, and the effect is far larger than the differences between runs.
