---
layout: default
title: "Design for the worst case: when the slower data structure wins"
description: "Why our order book keeps its queues in chunks, even though a linked list is faster for most trades"
date: 2026-12-26
---

## In short

We store the orders waiting at each price in small arrays (“chunks”) rather than in a linked list, even though the list is faster for most trades.

- **Most trades are tiny.** On three full days of real Nasdaq data (full Nvidia, Anthropic, and Apple trading days), about two thirds of trades filled a single waiting order. The list handles those 10 to 12% faster.
- **The rare big ones decide it.** The three largest trades on Nvidia’s day each filled more than 500 orders, up to 849. The slowest took 3.3 µs with chunks and 9.1 µs with the list.
- **The day’s total is close to a tie:** the list is between 0.2% faster and 5% slower, depending on the stock.

Why does the worst case matter so much? A matching engine handles a stock’s orders one at a time, so while a slow match runs, every order behind it waits. The difference comes from memory layout: chunks keep neighbouring orders side by side, and the list scatters them.

## What an order book does

An exchange keeps an **order book** for each stock: every offer to buy or sell that has not found a partner yet. Each offer, or **order**, has a side, a price and a number of shares.

Orders at the same price wait in a line, first come, first served. That line is a **price level**. When a new order can trade, it takes the best price first and, at each price, the order that has waited longest. This is a **match**.

![An order to buy 400 shares at up to $100.01 fills orders A and B at $100.00, then half of order C at $100.01. Orders D and E keep waiting.]({{ "/assets/images/design-for-the-worst-case/order-book.png" | relative_url }})

*Invented example: the sell side of an order book.*

This match filled three orders over two price levels. Those two counts, orders filled and levels touched, are how we measure a match’s size below. A match that fills many orders is called a **sweep**.

So each price level is a queue that must do three things fast:

- **Add** an order at the back.
- **Match** orders from the front, one after another.
- **Cancel** an order from anywhere, because traders change their minds.

## Two ways to store the queue

We built the same order book twice and changed only this queue. The code is on GitHub: [the linked list](https://github.com/jdnking1/stockex/blob/612e9098b7c78dcad21aec7198c88243b1223d77/src/book/list_queue.hpp) and [the chunk queue](https://github.com/jdnking1/stockex/blob/612e9098b7c78dcad21aec7198c88243b1223d77/src/book/chunk_queue.hpp).

![The same queue stored two ways. In the linked list, orders A, B, D, E and F are spread across memory and joined by pointers. In the chunks, A, B, D and E sit side by side with a hole where C was cancelled, and F is in a second chunk linked to the first.]({{ "/assets/images/design-for-the-worst-case/list-and-chunks.png" | relative_url }})

*Simplified: a real chunk holds 64 orders.*

**The linked list** gives each order its own small block of memory, with a pointer to the order before it and one to the order after. Adding means linking a block at the end. Cancelling means joining its two neighbours. Both are short, fixed jobs, wherever the order is.

**The chunk queue** stores 64 orders side by side in an array, and links to another chunk when that one is full. A bitmap records which slots still hold a live order. A cancel clears one bit and leaves a hole. A match finds the next live order with a single “find the first set bit” instruction.

Why would the layout matter? A processor reads memory in blocks of 64 bytes, called **cache lines**, and keeps recent ones in three caches: L1, L2 and L3, each bigger and slower than the one before. An order here takes 16 bytes, so one line of a chunk brings in up to four orders at once.

A list block is 48 bytes, and the next one can be anywhere. The processor cannot even start fetching it until the current one has arrived and revealed the address.

## The lab

Every number comes from one desktop: an AMD Ryzen 9 9950X3D running Arch Linux. The processor has two groups of eight cores, called chiplets. One of them carries extra L3 cache, which AMD calls 3D V-Cache, and the benchmarks run there.

Seven of that chiplet’s eight cores are closed to the operating system (`isolcpus`, `nohz_full`, `rcu_nocbs`). The system and its interrupts keep the eighth core and the whole other chiplet.

A script prepares each session. It turns off the second hardware thread of each benchmark core, fixes the clock speed and moves interrupts away. It also sets `perf_event_paranoid`, so the counters include time spent in the kernel.

**Timing.** We time every single operation in processor cycles, read with the `rdpmc` instruction. The usual choice, the time stamp counter, advances in 10 ns steps on this processor, which is too coarse for operations that take 10 to 30 ns. The clock is fixed at 4.29 GHz, so one nanosecond is about 4.3 cycles.

- Each timed operation also counts the instructions it ran. Cache lines and wrong branch guesses can also be counted.
- The cost of reading the counters, measured on empty start/stop pairs, is subtracted from every sample.
- The replay regularly clears its own data from the caches, so that it doesn’t push the book’s data out.

**Comparisons.** Two books take turns in our replay benchmark, `abReplay`, over 10 rounds in random order. Each run follows an untimed warm-up pass.

- Each run gives one value per metric, such as the average or the slowest 1%, and we compare the two books on the median of their runs.
- A difference counts only when its 95% confidence interval excludes zero and a rank test (Mann-Whitney) gives p < 0.05.
- Running a book against itself shows the noise: averages and percentiles up to the slowest 1% agree within about 1%.

## Real data: three days of Nasdaq

We replayed three full days of Nasdaq’s order-by-order feed (TotalView-ITCH, data provided by [Databento](https://databento.com)) through both books: every order added, cancelled or traded.

| Stock and day | Orders added | Matches | Why this day |
| --- | --- | --- | --- |
| Nvidia (NVDA), 24 Nov 2026 | 12.7M | 250,943 | A very busy, very deep book |
| Anthropic (ANT), 19 Nov 2026 | 5.8M | 357,779 | Its first day of trading |
| Apple (AAPL), 9 Apr 2025 | 8.3M | 254,656 | A volatile day (reversal of tariffs in the US) |

The book does the matching itself, and its result must be exactly the trades Nasdaq reported. A book that gets one fill wrong never gets timed.

One limit: some trades are replayed as reported instead of matched by the book, so they are not in the match figures. They are auctions, trades where the feed does not say which side started the trade, and a few filled out of arrival order. They make up 9% of executions on Nvidia’s day and 24% on Anthropic’s.

## What real matches look like

About two thirds of matches fill exactly one order, and nearly all fill eight or fewer.

| Day | Fill 1 order | Fill 8 or fewer | Fill more than 32 | Stay at one price |
| --- | --- | --- | --- | --- |
| NVDA | 65.7% | 99.0% | 0.08% (200 matches) | 98.4% |
| ANT | 63.0% | 97.6% | 0.35% (1,252 matches) | 97.0% |
| AAPL | 67.3% | 99.6% | 0.03% (78 matches) | 96.8% |

The largest match in the data, on Anthropic’s first day, filled 964 orders at once.

This shape is what makes the choice hard. The common case is one order, where a clever layout has nothing to offer. The case that needs the layout comes up 78 to 1,252 times a day.

## Small matches: the list wins

A match that fills one order takes about 69 cycles (16 ns) with the list and 78 (18 ns) with chunks. The list keeps its lead up to eight orders on Anthropic’s day.

![Line chart of processor cycles per order filled, by size of the match. Chunks fall from 78 cycles for one order to 14 on the largest matches. The linked list starts at 69, stops falling after 9 to 16 orders and climbs back to 42.]({{ "/assets/images/design-for-the-worst-case/cost-per-order.png" | relative_url }})

*ANT, 19 Nov 2026. 357,779 matches, median of 10 runs per book.*

On Nvidia and Apple the list holds on longer: the two draw level at 17 to 32 orders.

We also counted what happens inside the processor. For a match of one order on Anthropic’s day, the two books behave alike: both almost never fetch from L3 or main memory, and in both the processor wrongly guesses the code’s next step about once per match.

Chunks simply do more work: 26 more instructions per match. They look up the next live slot, clear its bit, keep two counters and check whether the chunk is now empty. With one order to fill, that bookkeeping buys nothing.

## Big sweeps: the chunks win

The slowest match of the day takes about three times longer with the list, on all three days.

| Day | Slowest 1 in 10,000: chunks | Slowest 1 in 10,000: list | Slowest match: chunks | Slowest match: list |
| --- | --- | --- | --- | --- |
| NVDA | 0.62 µs | 0.99 µs | 3.31 µs | 9.14 µs |
| ANT | 1.33 µs | 3.74 µs | 3.32 µs | 10.66 µs |
| AAPL | 0.38 µs | 0.47 µs | 0.98 µs | 2.71 µs |

The reason is waiting, not work. Take Anthropic’s matches of 129 to 256 orders, which fill about 175 orders on average, in a separate run with the cache counters on:

| Per match | Chunks | List |
| --- | --- | --- |
| Instructions | 12,887 | 10,423 |
| Cache lines fetched from L3 | 20 | 181 |
| Cycles | 2,597 | 6,893 |

The list runs fewer instructions and still takes 2.7 times longer. It fetches about one line from L3 for every order, because each order sits in its own corner of memory.

Chunks fetch about one line for every nine orders. Four orders share a cache line, and the processor spots the steady march through the array and fetches the next lines ahead of time (those are not in the count). The list gives it no pattern to spot.

Big sweeps also tend to come when the market is moving fast, which is when the most orders are waiting behind them.

## Which one we kept

We kept the chunks. Matches are only about 1% to 3% of a day’s operations, so we added up the time of every add, cancel and match. Over the whole day, the list is 1% slower on Nvidia, 5% slower on Anthropic and level on Apple. With totals this close, the worst case decides, and there the chunks are about three times faster.

That choice has a price:

- **Memory.** A price level with one order still takes a whole chunk, about 1 KB. Our standard setup reserves 42 MiB for chunks and 12 MiB for the list.
- **Slow adds.** On Nvidia, the slowest 1 in 1,000 adds takes 103 ns with chunks and 68 ns with the list.
- **Everyday matches.** Average match time is 13 to 15% lower with the list on Nvidia and Apple, and 2% lower on Anthropic.

For many quiet stocks on one machine, where sweeps are small and memory is shared, we would pick the list.

## Why 64 orders per chunk

We ran the same three days with 32 and 128 orders per chunk, and 64 is the best balance.

| Compared with 64 | 32 orders | 128 orders |
| --- | --- | --- |
| Average match | 1% faster to 3% slower | 9% to 10% slower |
| Slowest 1 in 10,000 matches | 8% to 12% slower | 16% to 25% slower |
| Total time over the day | 0% to 2% slower | 1% faster to 2% slower |
| Memory reserved, standard setup (64: 42 MiB) | 26 MiB | 74 MiB |

The processor works on 64 bits at a time, so 64 orders need exactly one word of bitmap. With 128 there are two words to check, and an average match runs 15% to 18% more instructions.

With 32 the bitmap still fits in one word, but a big sweep has to move to a new chunk twice as often. The size of 128 does have one advantage: on Anthropic’s day, cancels were about 4% faster on average.

## What we learned

- **When the averages are close, design for the worst case.** The list saves about 2 ns on a match of one order. The chunks save about 6 µs on Nvidia’s largest one.
- **“Linked lists are slow” is only half true.** They are slow to walk. When you take one item from the front, there is nothing to walk.
- **Look at the size of real operations first.** Without the match sizes, the average said “list” and the worst case said “chunks”, with no hint why.
- **Count waits as well as instructions.** The slower book ran fewer instructions. Only the cache counters explained it.
