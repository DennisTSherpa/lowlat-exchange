# Benchmarks

All numbers come from the commands below, so anyone can rerun them. Latency numbers depend heavily on the machine, so always compare runs on the same machine.

## How to reproduce

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
./build/latency            # per-operation latency percentiles, 1,000,000 actions
./build/latency 1000000 20000   # same, sparse book: prices spread over mid +/- 20,000 ticks
./build/order_book_bench   # Google Benchmark throughput
./build/queue_latency 1000000 1 2   # thread hand-off, threads pinned to cores 1 and 2

# end to end over TCP (two terminals)
./build/exchange_server 9000
./build/load_client 9000 200000

# the same, with both sides busy-polling
./build/exchange_server --busy-poll 9000
./build/load_client --busy-poll 9000 200000

# engine on its own thread, threads pinned; latency, then pipelined throughput
./build/exchange_server --engine-thread --pin-network 1 --pin-engine 2 9000
./build/load_client --busy-poll --pin 3 9000 100000
./build/load_client --busy-poll --pin 3 --window 64 9000 1000000

# market-data feed: server publishes book changes over UDP, feed_client rebuilds the book
./build/exchange_server --engine-thread --feed 9100 9000
./build/feed_client --buffer 8388608 9100    # start before the load client; stops 1 s after the feed goes quiet
./build/load_client --busy-poll --window 64 9000 1000000
```

The workload is fixed by a random seed (see `cpp/bench/workload.hpp`). It is about 70% new limit orders within ±50 ticks of a mid price and 30% cancels of recent orders. Roughly half the orders trade.

## Market-data feed over UDP (improvement, 2026-12-30)

**What changed:** `exchange_server --feed PORT` publishes every change to the book as UDP packets to `127.0.0.1:PORT` ([`market_data.hpp`](cpp/include/exchange/market_data.hpp)). Two 14-byte message types: **level update** (side, price, new total quantity; 0 = level gone) and **trade** (aggressor side, price, quantity). A packet is a 10-byte header (sequence number of its first message, message count) plus up to 99 messages, under 1,400 bytes. New `feed_client` listens, rebuilds the book from the feed alone, and reports sequence gaps. The server can't be slowed by a listener: sends are non-blocking and a packet the kernel refuses is dropped and counted.

**Two fixes the first version needed** (engine-thread server, pipelined `load_client --window 64`, 1,000,000 requests, 4-vCPU VM, 3 runs each):

| Version | Packets sent | Throughput |
|---------|--------------|------------|
| no feed | - | 3.8-4.6 M requests/s |
| feed, one packet per request, level totals summed by walking the queue | 760,773 | 0.16-0.20 M/s |
| + packets filled until the engine runs out of requests | 22,620 | 0.23-0.26 M/s |
| one packet per request, + running total kept per level | 760,773 | 0.63-0.65 M/s |
| **both** | **~22,600** | **3.6-4.1 M/s** |

- **Level totals:** a level update needs the total quantity at a price. `OrderBook::level_total` used to add up every order in the level's queue. In this workload levels hold hundreds of orders by the end, so each update cost a long walk through the order pool. Each `Level` now keeps `total`, updated when an order rests, fills or is cancelled. The matching engine's own latency is unchanged (`./build/latency`, alternated 5x, `taskset -c 2`: p50 66-67 ns before and after, p99 197-202 vs 198-211 ns). This also makes `depth()` (the web view's ladder) constant time per level.
- **Batching:** each `sendto()` is a system call (~1-2 µs), 20-40x the cost of matching an order. `FeedPublisher::add` collects messages and only sends when a packet is full or `flush()` is called. The engine thread flushes whenever its request queue is empty, so a lone request still goes out at once, and a burst goes out as full packets (~68 messages per packet here instead of ~2).

**Latency with the feed on** (one request at a time, `load_client --busy-poll`, 100,000 requests, 5 runs, range of p50):

| Server | Feed off | Feed on |
|--------|----------|---------|
| single thread, busy-poll (pinned: server 1, client 2, listener 3) | 6.1-6.4 µs | 6.3-7.9 µs |
| engine thread | 6.9-7.2 µs | 6.6-6.9 µs |

The single-thread server sends the packet before the response, so the client waits for the extra system call (~1.5 µs). The engine thread sends its packet after pushing the response, so it costs the client nothing.

**Packet loss:** in 12 pipelined runs, one run with the kernel's default 208 KB receive buffer lost 2 packets (670 messages); `feed_client` reported the gaps and marked its book stale. With `--buffer 8388608` (the kernel capped it at 4 MB here) no run lost anything. Every one-at-a-time run delivered every packet, and the rebuilt book matched.

### What these numbers say

- **Measure the whole path.** The feed's own code was cheap; the slowdown came from a helper (`level_total`) that had been fine while only the web view called it.
- **UDP is the right tool for a feed, but loss is real** even on one machine, as soon as the listener falls behind. Sequence numbers make loss visible. Sending totals (not changes) means a lost level heals the next time it changes; a real feed would also offer a snapshot to resync, which is a later step.

## Bitmap for the best-price search (improvement, 2026-12-29)

**What changed:** when the best level of a side empties, the [`PriceLadder`](cpp/include/exchange/price_ladder.hpp) used to step one tick at a time until it found a non-empty level. In a sparse book (big gaps between prices) that is thousands of steps. Now the ladder also keeps a bitmap: one bit per price tick, set while that level holds orders. To find the next level it masks off the bits on the wrong side in the current 64-bit word, then moves word by word until a word is not zero, and `std::countr_zero` / `std::countl_zero` (one CPU instruction each) give the exact tick. Empty prices are skipped 64 at a time. The depth walk (`for_each_level`) uses the same search. The bitmap is 1/64 the size of the levels array (512 bytes for the starting 4,096-tick window) and is rebuilt when the window grows.

**New workload knob:** `./build/latency <actions> <half_band>` and `BM_MixedWorkload/<half_band>` draw prices from mid ± `half_band` ticks. 50 (the default) is the dense book used in every earlier entry; 5,000 and 20,000 give sparse books.

**Same method as before** (4-vCPU shared cloud VM, 1,000,000 actions, `taskset -c 2`, old and new binaries run alternately five times, middle value of each column):

| Book | Version | p50 | p90 | p99 | p99.9 |
|------|---------|-----|-----|-----|-------|
| dense (± 50) | tick-by-tick walk (before) | 61 ns | 109 ns | 234 ns | 1172 ns |
| dense (± 50) | **bitmap (after)** | **55 ns** | **97 ns** | **226 ns** | **1103 ns** |
| sparse (± 5,000) | tick-by-tick walk (before) | 50 ns | 287 ns | 998 ns | 1567 ns |
| sparse (± 5,000) | **bitmap (after)** | **52 ns** | **104 ns** | **234 ns** | **1048 ns** |
| sparse (± 20,000) | tick-by-tick walk (before) | 64 ns | 1000 ns | 4850 ns | 8678 ns |
| sparse (± 20,000) | **bitmap (after)** | **65 ns** | **151 ns** | **343 ns** | **1296 ns** |

The max was VM noise in every run (0.06 to 1.6 ms). Today's VM was slower than on 2026-12-24, so the dense numbers are higher than that entry's for both versions.

Throughput (`./build/order_book_bench --benchmark_min_time=0.2s`, same core, alternated, range over the runs): sparse mixed workload (± 20,000) 3.0-3.8 → 14.6-17.1 million actions/s (about 4x); dense mixed workload 24.3-27.8 before vs 26.5-29.4 after (within noise).

### What these numbers say

- **The dense book is unchanged** within noise: there the next level is a tick or two away either way, and setting/clearing a bit costs about nothing.
- **The sparse book's tail fell ~14x at p99** (4.85 µs → 0.34 µs at ± 20,000). The old walk's cost grew with the size of the gap; the bitmap's grows with the gap divided by 64.
- **Worst case is still linear**, just 64x smaller: two orders 4 million ticks apart means scanning ~65,000 words. A second, smaller bitmap (one bit per word) would make that ~1,000 steps; not needed for any workload here, so kept simple.

## Engine thread behind the TCP server (improvement, 2026-12-28)

**What changed:** `exchange_server --engine-thread` splits the server into a network thread and an engine thread joined by two lock-free `SpscQueue`s. The network thread busy-polls the socket, reads up to 4 KB per `read()`, and sends all ready responses with one `write()`. Optional CPU pinning for every thread (`--pin-network`, `--pin-engine`, `load_client --pin`). `load_client --window N` sends N requests in one write before reading the responses, and reports throughput.

**Method:** 4-vCPU shared cloud VM, loopback, client busy-polling in every row. Latency: 100,000 requests one at a time, 5 runs, range shown. Throughput: 1,000,000 requests in windows of 64, 3 runs. Pinned rows use network thread core 1, engine core 2, client core 3. The "before" row is the previous commit's binaries, run alternately with the new ones.

| Server | p50 | p99 | p99.9 |
|--------|-----|-----|-------|
| busy-poll, one thread (before) | 2.5-5.2 µs | 3.5-16 µs | 24-66 µs |
| busy-poll, one thread, pinned | 5.1-6.3 µs | 6.6-18 µs | 26-42 µs |
| engine thread | 2.9-5.8 µs | 4.2-17 µs | 28-38 µs |
| engine thread, pinned | 5.5-6.0 µs | 9.7-21 µs | 30-57 µs |

| Server, window 64 | throughput |
|-------------------|------------|
| busy-poll, one thread | 0.37-0.57 M requests/s |
| engine thread | 4.3-5.5 M requests/s |
| engine thread, pinned | 3.2-6.2 M requests/s |
| engine thread, window 2 (almost no pipelining) | 0.40-0.54 M requests/s |

The max was VM noise in every row (0.1-3 ms).

### What these numbers say

- **No latency win for one request at a time.** The median moves between ~2.5 µs and ~5-6 µs from run to run in every mode (it depends on where the VM places the threads), and within each band the engine thread is equal or ~0.5 µs slower: each request now makes two extra core-to-core hops (~300 ns each, see the queue numbers below). The kernel's loopback path still dominates.
- **Throughput goes up ~12x with pipelining.** The honest reason: most of it is batching system calls. With a window of 64 the network thread usually gets many requests from one `read()` and answers them with one `write()`, while the single-thread server still makes one `read()` and one `write()` per request. With a window of 2 the engine thread is no faster than one thread. A single-thread server that batched its reads would close much of the gap; what the second thread adds is that matching and socket work overlap, and the engine core never runs kernel code.
- **Pinning gave no clear improvement here.** With three spinning threads (client, network, engine) on a 4-vCPU VM, the virtual cores share physical cores with each other and with other tenants. On a dedicated machine with isolated cores (`isolcpus`) pinning normally matters much more.
- **Cost:** the engine-thread server keeps two cores at 100%.

## Lock-free SPSC queue (improvement, 2026-12-25)

**What changed:** new [`SpscQueue`](cpp/include/exchange/spsc_queue.hpp), a fixed-size single-producer single-consumer queue with no locks (two atomic counters with release/acquire, counters on separate cache lines, each side caching the other's counter). It is the building block for splitting the server into a network thread and an engine thread. New benchmark [`queue_latency`](cpp/bench/queue_latency.cpp) compares it with two mutex queues that use the same ring buffer, so only the way the threads coordinate differs.

**Method:** 4-vCPU shared cloud VM, threads pinned to cores 1 and 2 (`./build/queue_latency 1000000 1 2`), three runs. Round trip = thread A sends a number, thread B sends it back over a second queue (two hand-offs). Throughput = 10,000,000 numbers one way. Range over the three runs:

| Queue | round trip p50 | p99 | p99.9 | one-way throughput |
|-------|----------------|-----|-------|--------------------|
| mutex + condition variable (receiver sleeps) | 22.7-23.1 µs | 40-42 µs | 65-80 µs | 3.6-3.9 M/s |
| mutex + spinning | 3.5-5.4 µs | 28-30 µs | 42-49 µs | 4.9-6.4 M/s |
| lock-free, no cached counters (tried, see below) | 0.93-1.06 µs | 1.4-1.6 µs | ~12 µs | 14.8-20.5 M/s |
| **lock-free SPSC** | **0.59-0.93 µs** | **0.78-1.25 µs** | **7-12 µs** | **33.6-44.0 M/s** |

The max was VM noise for every queue (0.1-2 ms).

### What these numbers say

- **Sleeping is the big cost.** The condition-variable queue's ~23 µs round trip is two thread wake-ups, the same effect busy-polling removed from TCP order entry.
- **Locks are the next cost, mostly in the tail.** Spinning on a mutex queue brings the median to ~4 µs, but p99 stays near 30 µs: when both threads want the lock, one waits, and sometimes the operating system parks it.
- **Lock-free: ~25x faster median than the textbook queue, ~6x faster than spinning on a mutex, and the p99 is ~30x lower than the mutex queues.** One hand-off is about half a round trip, ~300-450 ns here. Most of that is the cache line carrying the counter moving between the two cores, which is slow on a virtual machine; on a dedicated server it is typically closer to 100 ns.
- **Caching the other side's counter roughly doubled throughput** (~18 → ~38 M/s) and cut the median round trip ~30%. Without it, every push reads the consumer's cache line and every pop reads the producer's, so the line bounces between cores on every call.
- **Cost:** both threads spin at 100% of a core while waiting, like busy-polling.

## Array-indexed price levels (improvement, 2026-12-24)

**What changed:** each side of the book was a `std::map<Price, Level>`, a balanced tree. Opening a new price level allocated a tree node, and finding a price walked down the tree. Now each side is a [`PriceLadder`](cpp/include/exchange/price_ladder.hpp): one array with an entry per price tick, so the level at price `p` is `levels[p - base]`.

- **Best price:** remembered in a variable. When the best level empties, step one tick at a time away from the market to the next non-empty level. A count of non-empty levels says when the side is empty, so the walk always finds one.
- **Window:** the array starts at 4,096 ticks per side, centred on the first order's price. A price outside it doubles the array towards that price (copying the old levels across), or, if the side is empty, just moves the window. Both are rare after warm-up.
- **Price band:** a price more than 4,194,304 ticks (`kMaxLevels`, at most 48 MB per side) from its side's window is ignored, like a zero-quantity order. Real venues reject far-away prices too.

**Same method as before** (4-vCPU shared cloud VM, 1,000,000 actions, `taskset -c 2`, old and new binaries run alternately five times, middle value of each column). Today's VM was faster than yesterday's, so both versions were rerun side by side:

| Version | allocations per action | p50 | p90 | p99 | p99.9 |
|---------|-----------------------|-----|-----|-----|-------|
| `std::map` per side (before) | 0.24 | 61 ns | 101 ns | 185 ns | 378 ns |
| **price ladder (after)** | **0** | **47 ns** | **85 ns** | **164 ns** | **350 ns** |

The five runs did not overlap at p50 (61-62 ns before, 47-48 ns after). The max was VM noise in both (26 µs to 0.24 ms).

Throughput (`./build/order_book_bench --benchmark_min_time=0.2s`, same core, alternated three times, middle run): mixed workload 23.1 → 27.4 million actions/s (+19%), resting-only adds 24.2 → 29.0 million/s (+20%).

### What these numbers say

- **The book now makes no heap allocations while trading**, measured over a million actions (from 1.63 per action at the start of this series). The ~22 ns clock read is included in every sample, so the book's own median is about 25 ns.
- **p50 improved ~23%, the tail less (~7-15%).** Finding a level is now one array index instead of a tree walk, which helps every order. The remaining slow cases are mostly cache misses into the 32 MB id index and order pool.
- **Trade-off: sparse books.** If the best level empties and the next order is far away, the walk steps over every empty tick in between (the randomized test checks 60,000-tick gaps for correctness). Near the market levels are dense, so in this workload the walk is a step or two. A real fix for sparse books would be a bitmap of non-empty levels (done on 2026-12-29, see above).
- **Trade-off: memory.** 4,096 levels × 8 bytes × 2 sides = 64 KB up front, more if prices spread out.
- **Use the `--benchmark_min_time` flag.** Each benchmark iteration builds a fresh book (32 MB id index) with the timer paused. A faster book means more iterations, so with the default time setting the run can take many minutes of untimed setup.

## Flat id index: open addressing (improvement, 2026-12-23)

**What changed:** the book finds a resting order by id (for cancel and when a fill removes it) through a hash table. It used to be `std::unordered_map<OrderId, Slot>`, which allocates one heap node per entry and frees it on removal. Now it is [`IdIndex`](cpp/include/exchange/id_index.hpp): one array of `{id, slot}` entries, sized up front to at least twice the expected number of orders and a power of two.

- **Insert:** start at position `id & (size - 1)`; if taken, try the next position, until a free one is found (*linear probing*).
- **Find:** walk the same way; stop at the id or at a free entry.
- **Erase:** free the entry, then shift later entries back into the gap when their walk passes through it (*backward-shift deletion*), so there are no "deleted" markers and lookups never stop too early.
- The array stays at most half full, so walks are short. If it ever fills past half it doubles (a slow call, but still correct; the randomized reference-book test forces this with a tiny reservation).

**Same machine and method as before** (4-vCPU shared cloud VM, 1,000,000 actions, `taskset -c 2`, old and new binaries run alternately five times, middle value of each column):

| Version | allocations per action | p50 | p90 | p99 | p99.9 |
|---------|-----------------------|-----|-----|-----|-------|
| `std::unordered_map` (before) | 0.67 | 133 ns | 252 ns | 492 ns | 1990 ns |
| flat index, scrambled hash (tried, dropped) | 0.24 | 190 ns | 312 ns | 564 ns | 2105 ns |
| **flat index, `id & mask` (after)** | **0.24** | **81 ns** | **155 ns** | **307 ns** | **747 ns** |

Throughput (`./build/order_book_bench --benchmark_filter=Mixed`, same core, alternated three times, middle run): mixed workload 10.3 → 13.7 million actions/s (+33%).

### What these numbers say

- **Allocations per action fell from 0.67 to 0.24.** What is left is the `std::map` node created when an order opens a new price level. Next step: an array indexed by price (done, see above).
- **The hash function mattered more than the allocation.** The first version multiplied the id by a large constant to scatter ids evenly ("Fibonacci hashing"). With a 1,000,000-order reservation the array is 32 MB, and scattered ids meant nearly every lookup was a cache miss: it was *slower* than `std::unordered_map` (p50 190 ns vs 133 ns). Using `id & mask` keeps ids that arrive close together in neighbouring entries, so they share cache lines. `std::hash<uint64_t>` is also the identity in common standard libraries, which is partly why the old map did well.
- **Trade-off:** `id & mask` is fast for ids that count up, which is how this workload, the simulator and most venues assign them. Ids chosen to collide (all multiples of the array size) would make walks long. Here clients pick their own ids; a real venue would assign ids itself, which removes that risk.
- **p99.9 dropped the most (~2.7x).** The old map's slow tail came from allocator calls and from chasing node pointers spread around the heap.
- The "before" numbers are slower than the "after" numbers in yesterday's table: same code, a noisier day on a shared VM. Both versions were rerun side by side.

## Reusable trade buffer: no allocation for trades (improvement, 2026-12-22)

**What changed:** `add_limit` and `add_market` used to return a new `std::vector<Trade>`. Every order that traded paid for a heap allocation for that vector, and a free when the caller dropped it. Now the hot path takes a vector from the caller and appends to it: `book.add_limit(order, trades)`. The caller keeps one vector, calls `clear()` before each order, and passes it in again. `clear()` sets the size to 0 but keeps the memory, so after warm-up no memory is ever requested for trades. The TCP server, the matching engine and both benchmarks use it. The old vector-returning calls are still there as thin wrappers for tests, tools and Python.

**Same machine and method as the order pool run below** (4-vCPU shared cloud VM, 1,000,000 actions, `taskset -c 2`, old and new binaries run alternately five times, middle value of each column):

| Version | allocations per action | p50 | p90 | p99 | p99.9 |
|---------|-----------------------|-----|-----|-----|-------|
| returned `std::vector<Trade>` (before) | 1.20 | 110 ns | 212 ns | 448 ns | 1951 ns |
| **reused trade buffer (after)** | **0.67** | **108 ns** | **190 ns** | **360 ns** | **1812 ns** |

Throughput (`./build/order_book_bench --benchmark_filter=Mixed`, same core, alternated three times, middle run): mixed workload 11.0 → 13.0 million actions/s (+18%).

### What these numbers say

- **Allocations per action fell by 0.53**, about one per trading order, as expected.
- **p50 did not change in a way we can measure** (the five runs of each overlap: 91-129 ns before, 87-120 ns after). Orders that rest without trading never allocated a vector, and they are about half the workload.
- **p90 and p99 dropped ~10% and ~20%**, and throughput rose 18%. As with the order pool, removing allocator calls mostly trims the slower cases.
- **The max is still VM noise** (0.06 to 0.9 ms in both versions).
- **0.67 allocations per action are left:** the hash table node for each resting order's id and the `std::map` node when a new price level appears. Next steps: a flat (open addressing) id index (done, see above), then an array indexed by price.
- Note the "before" numbers here are a little faster than the "after" numbers in the order pool table: same code, different day on a shared VM. That is why every comparison reruns both versions side by side.

## Order pool: no allocation per resting order (improvement, 2026-12-21)

**What changed:** each price level used to be a `std::list<Order>`, which calls `operator new` for every order that rests and `operator delete` when it leaves. Now every order lives in one array reserved up front (the *order pool*). A level is a doubly linked list threaded through that array by index, and freed slots go on a free list to be reused. `./build/latency` now also counts heap allocations by replacing the global `operator new`.

**Same machine** (4-vCPU shared cloud VM), 1,000,000 actions, pinned to one core with `taskset -c 2`. Old and new binaries were run alternately, five times each; the table shows the middle value of each column.

| Version | allocations per action | p50 | p90 | p99 | p99.9 |
|---------|-----------------------|-----|-----|-----|-------|
| `std::list` per level (before) | 1.63 | 123 ns | 234 ns | 547 ns | 2295 ns |
| **order pool (after)** | **1.20** | **117 ns** | **215 ns** | **466 ns** | **2053 ns** |

Throughput (`./build/order_book_bench`, same core): mixed workload 9.15 → 10.31 million actions/s (+13%), resting-only adds 10.9 → 12.5 million/s (+14%).

### What these numbers say

- **The tail improved more than the median:** p99 is ~15% lower and p99.9 ~10% lower, while p50 moved only ~5%. Allocator calls are usually fast but sometimes slow, so removing them mostly trims the slow cases.
- **The max did not improve in a way we can measure.** It ranged from 0.9 to 4.7 ms in both versions. Those spikes are the shared VM taking the CPU away, not the book.
- **1.20 allocations per action are left:** the `std::vector<Trade>` each `add_limit` returns (about 0.5 per action), the hash table node for each resting order's id, and the `std::map` node when a new price level appears. Those are the next steps: a caller-supplied trade buffer, a flat (open addressing) id index, and an array indexed by price.

### A tried idea that made things worse

Giving the `std::map` and `std::unordered_map` a `std::pmr::unsynchronized_pool_resource` cut allocations to **0.52 per action**, but made the book **slower**: p50 ~134 ns vs ~117 ns, and slower at p90 and p99 too. The pool resource does more bookkeeping per request than glibc's `malloc`, whose per-thread cache already serves small blocks quickly. Fewer allocations only pay off when the replacement is cheaper, so this change was not kept.

## Busy-poll order entry (improvement, 2026-12-17)

**Same machine** (4-vCPU shared cloud VM), loopback, same workload as milestone 3. Each mode was run three times with 100,000 requests; the table shows each mode's middle run by p50. Blocking (the old behavior) was rerun on the same day so the comparison is fair.

| Server | Client | p50 | p90 | p99 | p99.9 | max |
|--------|--------|-----|-----|-----|-------|-----|
| blocking | blocking | 27.6 µs | 30.3 µs | 47.2 µs | 102 µs | 2.04 ms |
| busy-poll | blocking | 17.3 µs | 18.5 µs | 32.8 µs | 54 µs | 1.73 ms |
| blocking | busy-poll | 16.4 µs | 17.9 µs | 32.2 µs | 72 µs | 1.29 ms |
| **busy-poll** | **busy-poll** | **7.6 µs** | **8.1 µs** | **21.0 µs** | **40 µs** | **0.76 ms** |

All three busy-poll runs had a p50 between 6.5 and 7.7 µs; all three blocking runs were between 27.0 and 27.8 µs.

### What these numbers say

- **Busy-polling both sides makes the median round trip about 3.6x faster** (27.6 µs → 7.6 µs), and p99 more than 2x faster.
- **Each side saves about the same amount** (~10 µs). That is the cost of one sleeping thread being woken up by the kernel and scheduled back onto a CPU. A round trip has two such wake-ups, one on each side, so removing both removes ~20 µs.
- **What's left (~7 µs) is the system calls and the loopback network stack itself.** Getting below that needs kernel-bypass networking, which is out of scope here.
- **The cost:** each busy-polling side keeps one CPU core at 100% even when no messages arrive. Real trading systems accept this and give each hot thread its own core. On a machine with fewer free cores than spinning threads, busy-polling gets *slower*, because spinning threads fight for the CPU.
- **The max is still ~1 ms.** These outliers are the OS taking the CPU away for other work (other processes, interrupts). Pinning threads to reserved cores is the usual fix.

## Milestone 3: end to end over TCP

**Same machine.** Server and client run as two processes on the same VM and talk over loopback (127.0.0.1). The client sends one request, waits for the response, then sends the next. Each sample is a full round trip: client write → kernel → server read → match → server write → kernel → client read.

| Run | p50 | p90 | p99 | p99.9 | max |
|-----|-----|-----|-----|-------|-----|
| 1 | 30.9 µs | 38.8 µs | 70.4 µs | 234 µs | 4.75 ms |
| 2 | 29.6 µs | 38.4 µs | 65.1 µs | 170 µs | 6.45 ms |
| 3 | 30.0 µs | 38.4 µs | 71.9 µs | 250 µs | 4.11 ms |

200,000 requests per run. The server logged every request, and replaying each log gave the same 108,848 trades every time.

### What these numbers say

- **Matching is under 0.5% of the round trip.** The order book takes ~0.1 µs; the whole trip takes ~30 µs. Almost all of the time goes to the operating system: four system calls per round trip (two writes, two reads), and waking up a sleeping process each time a message arrives.
- This is why real trading systems spend so much effort on the network path (busy-polling instead of sleeping, pinning threads to cores, and eventually kernel-bypass networking), and comparatively little on the book itself.
- A simple next experiment is busy-polling. The receiver keeps checking the socket in a loop instead of sleeping in `read()`, which removes the wake-up cost at the price of one fully busy CPU core per side. (Done: see "Busy-poll order entry" above.)

## Milestone 2: no hash table resize during trading

**Same machine and settings as milestone 1.** Each row of the latency table is the old and new binary run back to back, three times over.

### Finding the cause

Milestone 1 showed a worst case of about 10 ms on every run. Logging the slowest operations together with the book size at that moment gave:

| Slow operation | Resting orders at that moment |
|---|---|
| 10.6 ms | 85,230 |
| 3.2 ms | 42,044 |
| 0.8 ms | 20,754 |
| 0.2 ms | 10,274 |

The sizes roughly double each time. A small test program printed the exact sizes at which `std::unordered_map` (GCC's standard library) grows its table: **5,088, 10,274, 20,754, 42,044 and 85,230**. They match exactly. Each growth step ("rehash") allocates a bigger table and moves every entry across, all inside one unlucky `add_limit` call.

### The fix

One line: the `OrderBook` constructor calls `locations_.reserve(expected_orders)` (default 1,000,000), so the table is big enough from the start and never grows while trading.

### Latency per operation, before and after

| Run | p50 | p90 | p99 | p99.9 | max |
|-----|-----|-----|-----|-------|-----|
| before | 152 ns | 346 ns | 729 ns | 2,702 ns | 9.97 ms |
| after  | 111 ns | 212 ns | 478 ns | 3,027 ns | 0.13 ms |
| before | 147 ns | 326 ns | 677 ns | 2,328 ns | 11.4 ms |
| after  | 117 ns | 235 ns | 563 ns | 3,695 ns | 0.72 ms |
| before | 162 ns | 385 ns | 813 ns | 4,144 ns | 10.1 ms |
| after  | 114 ns | 228 ns | 515 ns | 2,287 ns | 1.73 ms |

- **The max dropped from ~10 ms to 0.1–1.7 ms**, and the cliff no longer grows with the book.
- The median and p99 also improved by about 25–30%, probably because entries no longer get moved around in memory.
- p99.9 didn't change much. The remaining spikes vary from run to run, which points to the machine (a shared cloud VM) or to memory allocation in `std::map` and `std::list`, and not to the hash table. That's the next thing to investigate.
- **Trade-off:** reserving room for 1,000,000 orders costs about 8 MB of memory up front, even for an empty book.

### Throughput (`./build/order_book_bench`)

| Benchmark | Result |
|-----------|--------|
| Add 1,000 orders that don't trade | 13.4–14.0 M orders/s |
| Mixed workload, 100,000 actions | 10.3–11.3 M actions/s |

These numbers aren't directly comparable with milestone 1's. The benchmark now pauses the timer while the book is destroyed, because freeing the reserved table isn't part of trading.

## Determinism check

```bash
./build/record_session session.bin 1000000   # run the workload, log every event
./build/replay_session session.bin           # rebuild everything from the log
```

Both print the same summary, including a fingerprint (a hash) of every trade:

```
events:            1000000
trades:            541783
resting orders:    90890
best bid / ask:    9971 / 10018
trade fingerprint: fc48cffe340654e4
```

The log is 22 bytes per event, so 22 MB for a million events. CI runs this check on every push.

## Milestone 1: standard-library order book

**Machine:** shared 4-core cloud VM, Intel Xeon @ 2.10 GHz, GCC 13.3, `-O3` Release build, no CPU pinning or tuning.

### Latency per operation (`./build/latency`)

Each sample includes about 29 ns spent reading the clock.

| p50 | p90 | p99 | p99.9 | max |
|-----|-----|-----|-------|-----|
| 150 ns | 320 ns | 649 ns | 2,457 ns | 9.7 ms |

Three repeated runs gave a p50 of 148–203 ns and a p99 of 648–891 ns.

### Throughput (`./build/order_book_bench`)

| Benchmark | Result |
|-----------|--------|
| Add 1,000 orders that don't trade | 7.5 M orders/s |
| Mixed workload, 100,000 actions | 7.4 M actions/s |

### What these numbers say

- The typical operation takes a few hundred nanoseconds, which is fine for a first version.
- **The max (about 10 ms, the same on every run) is the interesting part.** It's a single operation that runs tens of thousands of times slower than usual. The suspected cause is the `std::unordered_map` of order ids resizing itself (rehashing) as the book grows. A shared VM pausing the process is another possibility. Milestone 2 starts by confirming the cause and then fixing it.
- Every add or cancel allocates memory (a `std::list` node, a map node, and the returned `std::vector`). Removing those allocations is the next planned optimization, measured against this table.
