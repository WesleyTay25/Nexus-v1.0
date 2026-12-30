# Experiment 2: Caching the queue cursors

## Summary

The pipeline benchmark suggested that passing messages between threads costs more than matching the orders. One suspect was the SPSC queue: every push and every pop read a cursor that the other thread keeps changing. I gave each side its own copy of the other side's cursor, so it only reads the real one when the queue looks full or empty. With 4 workers and evenly spread symbols, throughput went from 10.9 to 19.7 million orders per second (81% more), or from 1.58x to 2.85x the bare engine. A typical order also became 125 ns faster at 1 million orders per second.

## 1. The suspicion

With 4 workers, one worker's share of the symbols takes the bare engine about 60 ns per order. Four of them working in parallel could in theory reach about 15 ns. The pipeline took 92 ns, so something other than matching was holding it back.

The queue has two cursors. The producer writes `tail` and the consumer writes `head`. To know whether there was room, `push` read `head` every time. To know whether there was a message, `pop` read `tail` every time.

Each cursor already has its own cache line, so there is no **false sharing**, where two threads fight over a line without using the same data. But this is **true sharing**: both threads really do use the same cursor. Each time one thread changes its cursor, the other thread's copy of that cache line becomes invalid, and its next read has to fetch the line from the other core.

**My suspicion:** most of those reads are unnecessary, and they slow the pipeline down. If the queue had 500 free slots a moment ago, there is no need to check again before the next push.

## 2. The test

I used the pipeline benchmark, which measures the bare engine and the pipeline on the same orders.

| What | Why it is useful here |
|---|---|
| Throughput, `balanced` | 8 equally busy symbols. With 4 workers, matching takes the smallest share of the time, so a faster queue should show most |
| Throughput, `hot` and `single` | Uneven load. Most orders go through the same queue |
| Latency on a schedule | Shows what a single order gains, also when it's quiet |
| Bare engine | Doesn't use the queue at all, so it should not change. This is the control |

**Setup:** Apple M4 Pro, charger in, Low Power Mode off, 15 rounds. Both runs count as official.

## 3. What the benchmark showed

![Details of the pipeline benchmark before the change](images/02-before.png)

| Input | Bare engine | 1 worker | 2 workers | 4 workers |
|---|---|---|---|---|
| `balanced` | 6.9 M | 4.6 M | 9.4 M | 10.9 M |
| `hot` | 8.4 M | 5.2 M | 7.9 M | 8.8 M |
| `single` | 19.2 M | 7.6 M | 7.3 M | 5.0 M |

*Maximum throughput in orders per second.*

Two things pointed to the queues:

- **Going from 2 to 4 workers barely helped.** Twice as many workers gave only 15% more throughput.
- **With one symbol, idle workers made it slower.** Only one worker has orders in `single`, but going from 1 to 4 workers took throughput from 7.6 to 5.0 million. The extra workers do no matching. They only add queues that have to be checked.

This fits the suspicion, but doesn't prove it.

## 4. Confirming the cause

**Counting.** I added counters to a separate copy of the queue, and counted how many successful pushes and pops had to read the other side's cursor. In the original queue that is always 100%. This is what is left with the new queue:

| 8 equally busy symbols | Dispatcher pushes | Worker pops | Worker pushes | Aggregator pops |
|---|---|---|---|---|
| 1 worker, full speed | 99.5% | 0.1% | 0.1% | 70% |
| 2 workers, full speed | 49% | 10% | 0.1% | 65% |
| 4 workers, full speed | 22% | 19% | 0.1% | 50% |
| 4 workers, 1 M orders/s | 0.1% | 99.7% | 0.1% | 67% |

*Middle of 3 runs. Unsuccessful tries, while a thread is waiting, are not counted.*

An order causes 1.6 events on average, so it takes 5.2 pushes and pops to get through the pipeline. The original queue read the other side's cursor 5.2 times per order. With 4 workers at full speed, the new one does it **1.2 times**.

The table also shows when a copy doesn't help:

- **A queue that is always full.** With 1 worker, the dispatcher is faster than the worker. The queue is full almost all the time, so the dispatcher has to look before nearly every push.
- **A queue that is always empty.** At 1 million orders per second, a worker waits for each order. It has to look every time, because that is how it finds out that an order has arrived.

**Changing only this.** The real proof is the result in section 6. The queue is the only code that differs between the two runs, and the bare engine, which doesn't use it, stayed the same.

## 5. The fix

**The change:** each side keeps its own copy of the other side's cursor, and only reads the real one when the copy says the queue is full (`push`) or empty (`pop`).

```cpp
// push
if (tail - tail_.cached_other == N) {                                   // looks full, so get the real head
    tail_.cached_other = head_.value.load(std::memory_order_acquire);
    if (tail - tail_.cached_other == N) { return false; }               // really full
}
```

**Why an old copy is safe:** cursors only go up, so a copy is either right or too low.

- If the producer's copy of `head` is too low, the queue looks *fuller* than it is. It can never overwrite a message that hasn't been read.
- If the consumer's copy of `tail` is too low, the queue looks *emptier* than it is. It can never read a message that hasn't been written.

The worst case is one unnecessary look at the real cursor.

The copy doesn't have to be atomic, because only one thread uses it. It sits in the same cache line as the cursor that thread already owns.

**Other options:**

| Option | Why not now |
|---|---|
| Send several messages at once (batching) | Even fewer cursor updates, but an order may have to wait for others, which costs latency |
| Make the messages smaller | Each one is 104 bytes, and all of it moves between cores. Could help too, but it is a larger change and should be measured on its own |

**What I expected before measuring:**
- Higher throughput, because a thread can often handle many messages before it has to look again
- Almost no change in latency when it's quiet, because the queues are nearly empty then and the receiver still has to look every time
- The bare engine unchanged

## 6. Results after the fix

![Details of the pipeline benchmark after the change](images/02-after.png)

**Throughput**, in million orders per second:

| Input | Setup | Before | After | Change |
|---|---|---|---|---|
| `balanced` | Bare engine | 6.9 | 6.9 | 0% |
| | 1 worker | 4.6 | 5.0 | +8% |
| | 2 workers | 9.4 | 10.2 | +8% |
| | 4 workers | 10.9 | 19.7 | **+81%** |
| `hot` | Bare engine | 8.4 | 8.4 | 0% |
| | 1 worker | 5.2 | 5.8 | +12% |
| | 2 workers | 7.9 | 9.4 | +20% |
| | 4 workers | 8.8 | 11.4 | **+29%** |
| `single` | Bare engine | 19.2 | 20.0 | +4% |
| | 1 worker | 7.6 | 9.9 | +29% |
| | 2 workers | 7.3 | 9.8 | +35% |
| | 4 workers | 5.0 | 8.3 | **+65%** |

**The pipeline now scales much better.** Going from 2 to 4 workers gives 94% more throughput instead of 15%.

**1 and 2 workers gain less on `balanced`.** With 1 worker, matching itself is the limit: the bare engine alone needs 145 ns per order with all 8 books, and a faster queue can't change that.

**Latency** on `balanced`, typical / p99 in ns:

| Orders per second | 1 worker, before | 1 worker, after | 4 workers, before | 4 workers, after |
|---|---|---|---|---|
| 0.5 M | 417 / 1,125 | 375 / 1,083 | 667 / 1,333 | 500 / 1,125 |
| 1 M | 333 / 1,000 | 292 / 917 | 542 / 1,250 | 417 / 958 |
| 2 M | 333 / 1,083 | 292 / 875 | 542 / 1,500 | 417 / 917 |
| 4 M | unstable | unstable | 542 / 1,750 | 417 / 1,000 |
| 6 M | overloaded | overloaded | 625 / 2,542 | 417 / 1,042 |
| 8 M | overloaded | overloaded | unstable | 417 / 1,125 |
| 10 M | overloaded | overloaded | overloaded | 458 / 1,292 |

**4 workers now handle 10 million orders per second on a schedule, in all 15 rounds.** Before, 6 million was the highest rate they handled reliably. 10 million is also the highest rate I tested, so the real limit may be higher.

**My expectation about latency was wrong.** I expected almost no change when it's quiet, but a typical order became 125 ns faster with 4 workers. I had only thought about the receiver, which does still have to look every time. But the *sender* no longer has to: the table in section 4 shows that pushes go from 100% to 0.1%, even at 1 million orders per second. That is the most likely reason for the gain.

## 7. Conclusion

- **Passing messages was the main limit with 4 workers.** I changed nothing but the queue, and throughput went up by 81%.
- **Avoiding false sharing isn't enough.** The two cursors were already on separate cache lines. What was left was true sharing, and the only way to reduce that is to look less often.
- **Old information can be good enough.** The queue doesn't need to know exactly how full it is. It only needs to be sure that there is room.
- **The pipeline still loses in some cases.** With a single symbol, 4 workers reach only 0.42x the bare engine. When it's quiet, the bare engine is still faster: 125 ns against 292 ns with 1 worker, at 1 million orders per second.
