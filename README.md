# Low-Latency Exchange

A stock-exchange-style matching engine in C++, built step by step, with every latency claim backed by a benchmark you can rerun.

![Live web view](docs/screenshot.png)

The rule for this project is **simplest version first**. Each part starts with plain standard-library code that someone with foundation knowledge of C++ can follow. An optimization only goes in when a benchmark shows it helps, and the README explains it in plain words.

## Status

| Milestone | What | State |
|-----------|------|-------|
| 1 | Order book: add, cancel, match, with tests and benchmarks | ✅ done |
| 2 | Matching engine: market orders, event log, replay, 10 ms worst case fixed | ✅ done |
| 3 | Order entry over TCP, end-to-end latency | ✅ done |
| 4 | Python: bindings, market simulator, backtest | ✅ done |
| 5 | Live web view of the book, trades, P&L and latency | ✅ done |

## Build and test

You need CMake 3.20+, Ninja, a C++20 compiler (GCC 12+ or Clang 15+), and Python 3.9+ with its development headers.

- **Ubuntu / Debian:** `sudo apt install git cmake ninja-build g++ python3 python3-dev`
- **macOS:** `xcode-select --install`, then `brew install cmake ninja`
- **Windows:** use WSL (Ubuntu) and follow the Ubuntu line.

The Python module is built for whichever `python3` your terminal runs (`which python3`). If you later run the Python commands with a different Python, you'll get `No module named 'exchange_py'`. In that case, delete `build/` and build again.

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
./build/latency
./build/queue_latency 1000000 1 2   # thread hand-off, threads pinned to cores 1 and 2
./build/record_session session.bin && ./build/replay_session session.bin

# end to end over TCP (two terminals)
./build/exchange_server 9000 server.bin
./build/load_client 9000 200000
# add --busy-poll to both commands to spin instead of sleeping (faster, uses a full core each)
# or: exchange_server --engine-thread 9000 and load_client --busy-poll --window 64 9000 1000000
# market data: add --feed 9100 to exchange_server, and run ./build/feed_client 9100 in a third terminal
```

GoogleTest, Google Benchmark and pybind11 are downloaded automatically the first time you run CMake.

```bash
# Python tests and the market-making backtest
PYTHONPATH=build/python python3 -m unittest discover -s python/tests -v
PYTHONPATH=build/python python3 python/backtest/market_maker.py
PYTHONPATH=build/python python3 python/paper/paper_trader.py   # paper trading off the UDP feed

# live web view, then open http://127.0.0.1:8000
PYTHONPATH=build/python python3 python/web/server.py
```

## How the order book works

An **order book** lists everyone who wants to buy (bids) and sell (asks) at each price. A new order that can trade with the other side does so straight away. Whatever quantity is left rests in the book and waits.

The book uses **price-time priority**:
1. Better prices go first: the highest bid and the lowest ask.
2. At the same price, the earliest order goes first.

Every trade happens at the price of the order that was already waiting (the *maker*), not the price of the newcomer (the *taker*).

### Data structures ([`order_book.hpp`](cpp/include/exchange/order_book.hpp))

```
bids:  PriceLadder: array, one level per price tick, best bid remembered
asks:  PriceLadder: array, one level per price tick, best ask remembered
level: {head, tail} of a linked list of orders, oldest first
pool:  std::vector<order + prev/next index>   every resting order lives here
index: flat hash table (IdIndex), order id → slot in pool, for fast cancel
```

- **Matching a buy:** while the lowest ask is at or below the buy's price, trade with the oldest order at that price, then remove anything that's fully filled.
- **Resting:** append to the back of the list at that price, which keeps arrival order.
- **Cancel:** look the id up in the index and erase it from its list directly. There's no search.
- **Prices are integers** (ticks), not `double`, so prices compare exactly.
- **Market orders** use the same matching loop, but any price counts as crossing, and whatever quantity is left over is dropped instead of resting.
- **Orders live in a pre-allocated pool.** Instead of a `std::list` (one heap allocation per order), every order sits in one array reserved up front. The orders at a price are linked to each other by array index, and a freed slot goes on a free list so the next order reuses it. Resting an order no longer calls the allocator, which cut p99 latency by ~15%. See [BENCHMARKS.md](BENCHMARKS.md#order-pool-no-allocation-per-resting-order-improvement-2026-12-21).
- **Trades go into a buffer the caller reuses.** `book.add_limit(order, trades)` appends the trades to a vector the caller owns. The caller calls `trades.clear()` before each order, which empties the vector but keeps its memory, so matching never asks for new memory after warm-up. Returning a fresh `std::vector<Trade>` instead cost one heap allocation per order that traded. This cut p99 latency by ~20% and raised throughput ~18%. See [BENCHMARKS.md](BENCHMARKS.md#reusable-trade-buffer-no-allocation-for-trades-improvement-2026-12-22). The simpler `trades = book.add_limit(order)` still works for tests and Python.
- **The id index is one flat array.** `std::unordered_map` stores each entry in its own heap node, so every resting order cost an allocation. [`IdIndex`](cpp/include/exchange/id_index.hpp) is a small hash table that keeps all entries in one array sized up front: an id starts at position `id & (size - 1)` and, if that is taken, moves to the next free position (*linear probing*). Removal shifts the following entries back so no lookup ever stops early. Order ids are mostly sequential, so neighbouring ids sit next to each other in memory and stay in cache. This cut allocations per action from 0.67 to 0.24, p99 latency by ~35% and raised throughput ~33%. See [BENCHMARKS.md](BENCHMARKS.md#flat-id-index-open-addressing-improvement-2026-12-23).
- **Each side is an array indexed by price.** A `std::map` allocates a tree node for every new price level and walks a tree to find one. [`PriceLadder`](cpp/include/exchange/price_ladder.hpp) keeps one entry per tick in an array, so the level at price `p` is `levels[p - base]`. The best price is kept in a variable; when its level empties, a bitmap with one bit per tick (set while the level holds orders) finds the next non-empty level, skipping 64 empty prices per step with one count-zero-bits instruction. That keeps sparse books fast too (p99 4.85 µs → 0.34 µs with prices spread over ± 20,000 ticks; [details](BENCHMARKS.md#bitmap-for-the-best-price-search-improvement-2026-12-29)). The array covers a window of prices that grows (doubles) if an order lands outside it; a price more than ~4 million ticks away is ignored as outside the price band. With this the book makes **no heap allocations at all** while trading, p50 latency fell ~23% and throughput rose ~19%. See [BENCHMARKS.md](BENCHMARKS.md#array-indexed-price-levels-improvement-2026-12-24).
- **Room is reserved up front** in the id index, so it never has to resize in the middle of trading. Resizing once took 10 ms; see [BENCHMARKS.md](BENCHMARKS.md#milestone-2-no-hash-table-resize-during-trading) for how that was found.

## Matching engine and event log

```
event (add limit / add market / cancel)
   │
   ▼
MatchingEngine::process ──► append to event log file (22 bytes per event)
   │
   ▼
OrderBook ──► trades
```

- [`MatchingEngine`](cpp/include/exchange/matching_engine.hpp) is the single entry point. It writes each event to the log *before* applying it, so the log is a complete record of the session.
- The engine is **deterministic**. It has no clocks, no randomness and no threads, so the same events always produce the same trades.
- That means any session can be **replayed** from its log, so a bug seen once can be reproduced as many times as needed. `record_session` and `replay_session` show this: both print a fingerprint of every trade, and the two fingerprints match. CI checks this on every push.
- The log format ([`event_log.hpp`](cpp/include/exchange/event_log.hpp)) is fixed-size binary records: type, side, id, price, quantity. There's nothing to parse; the reader just copies the bytes back.

## Order entry over TCP

```
load_client ──22-byte request──► exchange_server ──► MatchingEngine ──► OrderBook
            ◄──17-byte response──
```

- **Messages are fixed-size binary** ([`wire.hpp`](cpp/include/exchange/wire.hpp)). A request is 22 bytes (type, side, id, price, quantity) and a response is 17 bytes (accepted or rejected, id, filled quantity, number of trades). There's no text parsing or JSON. The request is the exact same 22-byte record the event log stores, so a server's log is a recording of what it received.
- **The server** ([`tcp.cpp`](cpp/src/tcp.cpp)) uses plain blocking POSIX sockets and serves one client at a time. It reads a request, applies it, and sends exactly one response.
- **TCP is a stream, not a list of messages.** One `read()` may return half a message, or one and a half. `read_exact` loops until a whole message has arrived. This is the most common bug in hand-written network code.
- **`TCP_NODELAY`** turns off Nagle's algorithm, which would otherwise hold small messages back for a short while to batch them up.
- **Busy-polling (`--busy-poll`)** removes the biggest cost left on the path. With a normal (blocking) socket, a thread waiting in `read()` is put to sleep, and when a message arrives the kernel has to wake it and schedule it back onto a CPU, which takes ~10 µs. With busy-polling the socket is made non-blocking (`O_NONBLOCK`), so `read()` returns straight away with `EAGAIN` when nothing has arrived, and the thread just calls it again in a loop. The thread never sleeps, so there's nothing to wake up. The price is one CPU core at 100% per spinning thread. In code it is one `fcntl` call plus treating `EAGAIN` as "try again" in `read_exact`/`write_exact`. Round trip: **~28 µs → ~7 µs** median ([numbers](BENCHMARKS.md#busy-poll-order-entry-improvement-2026-12-17)).
- **Invalid requests are rejected:** unknown message types or sides, zero quantity, duplicate ids, and cancels of orders that aren't in the book.

## Passing messages between threads: lock-free SPSC queue

A real exchange splits work across threads: one reads the network, one runs the matching engine, one writes the log. Each pair needs a queue, and the obvious one (a `std::mutex` around a buffer, with a condition variable to wake the reader) is slow: locking costs time, and a sleeping thread takes ~10 µs to wake.

[`SpscQueue`](cpp/include/exchange/spsc_queue.hpp) is about 60 lines and uses no locks. It works because there is exactly **one producer and one consumer** (SPSC):

- A fixed array of slots (a power of two, so `index % size` is `index & (size - 1)`). Nothing is allocated after construction.
- Two counters: `tail` (items pushed, written only by the producer) and `head` (items popped, written only by the consumer). The queue holds `tail - head` items.
- **Push:** if not full, write the slot, then store `tail + 1` with `memory_order_release`. **Pop:** load `tail` with `memory_order_acquire`; if it is ahead of `head`, read the slot, then store `head + 1`. Release/acquire is the guarantee that a reader who sees the new counter also sees the slot that was written before it.
- `head` and `tail` sit on **separate 64-byte cache lines**, so the two cores don't keep stealing one line from each other (false sharing).
- Each side keeps a **private copy of the other side's counter** and only re-reads the shared one when the copy says "full" (or "empty"). This roughly doubled throughput.

Measured with [`queue_latency`](cpp/bench/queue_latency.cpp) (two threads pinned to two cores, ping-pong): round trip **~23 µs** with mutex + condition variable, **~4 µs** with mutex + spinning, **~0.6-0.9 µs** lock-free; one-way throughput **~4 → ~6 → ~40 million messages/s** ([numbers](BENCHMARKS.md#lock-free-spsc-queue-improvement-2026-12-25)).

### Engine on its own thread (`--engine-thread`)

```
network thread: socket ─► request queue ─►  engine thread  ─► response queue ─► socket
```

With `exchange_server --engine-thread` the server uses two threads joined by two `SpscQueue`s ([`tcp.cpp`](cpp/src/tcp.cpp), `serve_with_engine_thread`):

- **Network thread:** busy-polls a non-blocking socket. Each `read()` takes up to 4 KB, so one system call can bring in many requests; it cuts them into 22-byte requests (keeping a half-arrived one for next time) and pushes them onto the request queue. In the same loop it pops finished responses and sends all of them with **one** `write()`.
- **Engine thread:** pops a request, matches it, pushes the response. It never makes a system call, so its core's caches hold only the order book.
- **Back-pressure:** the network thread stops reading once ~840 requests are in flight, so the queues (1,024 slots each) can never overflow.
- **CPU pinning** (`--pin-network N`, `--pin-engine N`, and `load_client --pin N`, [`cpu.hpp`](cpp/include/exchange/cpu.hpp)) keeps each spinning thread on its own core.

`load_client --window 64` sends 64 requests in one `write()` before reading their responses (pipelining) and reports requests per second.

**Result, honestly:** with one request at a time, the extra thread doesn't help: round-trip latency stays ~3-6 µs, the same as the single-thread busy-poll server, because each request now makes two extra core-to-core hops. With pipelining, throughput goes from **~0.4 to ~5 million requests/s** (about 12x). Most of that comes from batching system calls (one read and one write per batch instead of per request), which this design makes natural; the single-thread loop still reads one request per call. Pinning made no clear difference on this 4-vCPU VM ([numbers](BENCHMARKS.md#engine-thread-behind-the-tcp-server-improvement-2026-12-28)).

## Market-data feed over UDP (`--feed`)

```
load_client ──TCP orders──► exchange_server ──UDP packets──► feed_client (rebuilds the book)
```

Order entry is private: one client, one TCP connection. Market data is public: everyone watching wants to know what changed in the book. `exchange_server --feed 9100` sends those changes as UDP packets to `127.0.0.1:9100` ([`market_data.hpp`](cpp/include/exchange/market_data.hpp), [`market_data.cpp`](cpp/src/market_data.cpp)).

- **Why UDP:** no connection and no acknowledgements, so one packet can serve any number of listeners and a slow listener can't slow the exchange down. The catch is that packets can be lost.
- **Two message types, 14 bytes each:** a **level update** gives the new *total* quantity at one price (0 = the level is gone), and a **trade** gives price, quantity and the side of the incoming order. `UpdateBuilder` works out the messages for each request: one trade message per fill, one level update per price that traded, and one for the order's own price if it rested or was cancelled.
- **Sequence numbers:** every message is numbered 1, 2, 3, ... and each packet starts with the number of its first message and a count. A listener that sees a packet start past the number it expected knows exactly how many messages it missed. [`feed_client`](cpp/tools/feed_client.cpp) counts these gaps and marks its book stale. Because level updates carry totals, a missed level heals the next time it changes.
- **Batching:** a packet costs one system call (~1-2 µs), far more than matching (~0.05 µs). Messages are collected and sent when a packet is full (99 messages) or when the engine has no more requests waiting. One order at a time still goes out at once; a burst goes out as full packets.
- **Running level totals:** each price level now keeps the total quantity of its orders, so a level update doesn't have to add up the whole queue. Without this, the feed cut pipelined throughput from ~4.3 to ~0.2 million requests/s.

With the feed on, pipelined throughput is **~3.6-4.1 million requests/s** (vs ~3.8-4.6 off), and one-at-a-time latency with the engine thread is unchanged ([numbers](BENCHMARKS.md#market-data-feed-over-udp-improvement-2026-12-30)). A test checks that the book rebuilt from the feed alone equals the engine's book after every one of 60,000 random requests.

## Python: simulator and market-making backtest

```
Python simulator + strategy ──pybind11──► the same C++ OrderBook
```

- **Bindings** ([`bindings.cpp`](python/bindings/bindings.cpp)) expose the C++ `OrderBook` to Python as the `exchange_py` module. Python uses the exact same matching code as the server, so there's only one implementation to trust.
- **Simulator** ([`simulator.py`](python/sim/simulator.py)): a hidden *fair price* moves randomly. Liquidity providers place limit orders a few ticks either side of it and cancel their oldest orders so the book stays a steady size, and noise traders send small market orders in random directions. One seed controls everything, so a run repeats exactly.
- **Market maker** ([`market_maker.py`](python/backtest/market_maker.py)): it keeps one bid and one ask around the mid price and earns the spread when others trade with it. **Inventory skew** shifts both quotes against its position: long means quote lower, so it sells more and buys less.
- **Edge per share** measures, for every fill, how far the trade price was from the fair price in the market maker's favour. It's a cleaner signal than profit, which swings with whatever inventory happens to be held.

### Results without costs

`python3 python/backtest/market_maker.py` runs 20,000 steps per run and averages 10 seeds. "±" is the spread (standard deviation) across seeds. A fast market means the fair price moves twice as fast per step. These first numbers (from milestone 4) charge no fees and send orders with zero delay:

| Scenario | PnL ($) | Edge per share (ticks) | Fills | Max position |
|----------|---------|------------------------|-------|--------------|
| calm market, no skew | 175.16 ± 17.51 | 1.13 ± 0.02 | 3,818 | 54 |
| calm market, skew | 116.93 ± 3.84 | 1.05 ± 0.02 | 2,853 | 17 |
| fast market, no skew | 53.38 ± 37.60 | 0.65 ± 0.10 | 1,669 | 54 |
| fast market, skew | 35.41 ± 4.22 | 0.78 ± 0.05 | 1,238 | 17 |

What this shows:
- **Making markets pays when the market is calm:** about a tick per share, close to the one-tick half spread it quotes.
- **A fast market costs it most of that. This is adverse selection.** When the price moves before the quotes are updated, the providers' fresh orders trade against the stale quotes, so the market maker sells just before prices rise and buys just before they fall. Edge per share drops from 1.13 to 0.65 ticks. This is the main reason trading firms care about speed: the faster you can update quotes, the less of this you suffer.
- **Skew trades profit for safety.** It quotes less aggressively on the side that would grow its position, so it gets fewer fills and earns less. But its largest position drops from 54 shares to 17, and the run-to-run spread of profit shrinks by 4–9×. Most real desks would take that trade.

### Adding real-world costs

A backtest that charges nothing flatters every strategy. The backtest now charges what a real market maker pays:

- **Fees.** Each fill pays a fee per share. A resting order that gets hit is the *maker* and pays `maker_fee`; an order that trades the moment it arrives is the *taker* and pays `taker_fee`. The "with costs" runs use $0.001 maker and $0.003 taker per share. Many US venues actually *pay* makers a rebate; we assume they don't, to stay cautious.
- **Order latency.** A quote decided at step *t* only reaches the book at step *t + 2*. Until then the old quotes stay live at their old prices, and a new quote can arrive already crossing the market, which makes it a taker.
- **Queue position.** The quotes go into the real C++ book, which fills orders at the same price oldest first, so a new quote waits behind every order already resting at that price. Nothing extra was needed for this: it comes free from using the real engine.
- **Position limit at the gateway.** The `max_inventory` check runs when orders reach the book, not when they were decided, so a late order can never push the position past the limit.
- **The mid price ignores our own quotes.** The market maker prices off everyone else's best bid and ask (found with `depth()`), so it never ends up following itself.
- **Risk numbers** ([`metrics.py`](python/backtest/metrics.py)): net P&L after fees, **Sharpe ratio** (average P&L per 1,000-step block divided by its standard deviation; the simulator has no calendar, so it isn't annualised), **max drawdown** (largest fall from a running peak), **turnover** (dollars traded) and **taker share** (how much of our volume crossed the spread).

Default strategy (half spread 1 tick, skew 0.1), 20,000 steps, 10 seeds:

| Scenario | Net PnL ($) | Fees ($) | Sharpe per 1k steps | Max drawdown ($) | Fills | Turnover ($) | Taker share |
|---|---|---|---|---|---|---|---|
| calm market, no costs | 116.93 ± 3.84 | 0.00 | 6.34 | 0.47 | 2,853 | 1,106,079 | 0% |
| calm market, fees | 105.86 ± 3.58 | 11.06 | 6.25 | 0.48 | 2,853 | 1,106,079 | 0% |
| calm market, fees + 2-step latency | 98.89 ± 4.51 | 11.46 | 5.61 | 0.75 | 2,932 | 1,139,167 | 0% |
| fast market, no costs | 35.41 ± 4.22 | 0.00 | 2.46 | 1.82 | 1,238 | 449,904 | 0% |
| fast market, fees | 30.90 ± 4.02 | 4.51 | 2.28 | 1.85 | 1,238 | 449,904 | 0% |
| fast market, fees + 2-step latency | 14.06 ± 5.42 | 6.10 | 0.78 | 4.02 | 1,548 | 565,467 | 4% |

- In a calm market, costs take about 15% of the profit. In a fast market they take **60%**: P&L drops from $35 to $14, Sharpe from 2.5 to 0.8 and drawdown doubles.
- **Latency hurts far more than fees in a fast market** ($17 vs $4.5). The two-step delay leaves stale quotes in the book for longer, so they are picked off more often (more fills, but worse ones), and 4% of volume ends up paying the taker fee. This is the same adverse selection as above, and the clearest argument in this repo for a fast engine.

### Fitting on one set of runs, testing on another

Picking parameters on the same data you report on overstates results. So the script picks the half spread (1–4 ticks) and skew (0–0.2) with the best average Sharpe on **training seeds 1–5 only**, then reports on **unseen seeds 101–110**, next to the default parameters as a baseline. All with fees and 2-step latency:

| Market, strategy | Net PnL ($) | Fees ($) | Sharpe per 1k steps | Max drawdown ($) | Fills | Turnover ($) | Taker share |
|---|---|---|---|---|---|---|---|
| calm: baseline (half spread 1, skew 0.1) | 99.18 ± 4.27 | 11.40 | 5.86 | 0.70 | 2,911 | 1,134,621 | 0% |
| calm: fitted (half spread 1, skew 0.1) | 99.18 ± 4.27 | 11.40 | 5.86 | 0.70 | 2,911 | 1,134,621 | 0% |
| fast: baseline (half spread 1, skew 0.1) | 13.51 ± 3.72 | 6.10 | 0.64 | 3.70 | 1,548 | 570,544 | 3% |
| fast: fitted (half spread 1, skew 0.1) | 13.51 ± 3.72 | 6.10 | 0.64 | 3.70 | 1,548 | 570,544 | 3% |

The search picked the default parameters in both markets, so there was no improvement to find on this grid. The out-of-sample numbers match the in-sample ones closely, which is what you expect when the test runs come from the same simulator.

### Keeping a quote's place in the queue

The orders at one price fill oldest first, so a quote that has waited longest gets filled first. The default market maker cancels and re-sends both quotes every step, even when the price hasn't changed, so it always goes back to the end of the line. With `keep_queue=True` it leaves a quote alone while its price is unchanged, and only cancels it when the price moves (a partly filled quote keeps its smaller remaining size; a fully filled one is replaced). This is how real market makers quote: every needless cancel throws away queue position.

Table 3 of the script, fees and 2-step latency, unseen seeds 101–110 (the keep-queue parameters were fitted on training seeds 1–5, same grid as above):

| Market, strategy | Net PnL ($) | Fees ($) | Sharpe per 1k steps | Max drawdown ($) | Fills | Turnover ($) | Taker share |
|---|---|---|---|---|---|---|---|
| calm: re-send every step (baseline) | 99.18 ± 4.27 | 11.40 | 5.86 | 0.70 | 2,911 | 1,134,621 | 0% |
| calm: keep queue place | 107.80 ± 4.10 | 11.35 | 6.50 | 0.61 | 3,159 | 1,128,840 | 0% |
| fast: re-send every step (baseline) | 13.51 ± 3.72 | 6.10 | 0.64 | 3.70 | 1,548 | 570,544 | 3% |
| fast: keep queue place | 26.48 ± 3.46 | 6.66 | 1.42 | 2.87 | 1,826 | 619,687 | 4% |

- **Queue place is worth about as much as the fees in the fast market:** net P&L roughly doubles ($13.51 → $26.48), Sharpe goes from 0.64 to 1.42 and drawdown falls. In the calm market it adds about 9% ($99.18 → $107.80).
- The grid fit picked the default half spread 1 and skew 0.1 again in both markets, so the fitted row equals the "keep queue place" row.
- This confirms the paper-trading result below with real orders in the real book (paper said $12.3 → $32.1 in the fast market; the backtest says $13.5 → $26.5, smaller, as expected when our orders also change the book for everyone else).
- Caveat: the simulator's traders don't react to how long our quotes rest, and real queues are much longer and more crowded. The gain on a real market would likely be smaller.

**Important:** all of this is *simulated* order flow, so it says how the strategy behaves under this model, not whether it would make money on a real market. Real historical data is the next step. Backtest results never guarantee live profits.

## Paper trading off the feed

```
simulator ──TCP orders──► exchange_server ──UDP feed──► paper_trader.py (virtual quotes, simulated fills)
```

Paper trading runs a strategy on a live feed without sending a single order. [`paper_trader.py`](python/paper/paper_trader.py) listens to the UDP feed, keeps its own copy of the book ([`feed.py`](python/paper/feed.py) decodes the packets with Python's `struct`), and runs the same market maker as the backtest. Its quotes are **virtual**: they never reach the exchange. Instead, the feed tells it when a real order at its price would have been filled:

- **Queue position:** a new virtual bid at price P joins the back of the queue, behind the quantity the feed shows at P. Sell trades at P use up that quantity first; only what is left fills us. When the level shrinks without a trade (a cancel), we can't tell who left, so we cautiously assume it was someone behind us.
- **Trade through:** a sell trade below our bid would have hit our bid first, so it fills us, at our price.
- **Crossing order:** a new ask that appears at or below our bid would have traded with us instead of resting.
- **Latency:** a quote decision becomes live `latency` later. **Taker fills:** a quote that crosses the book when it goes live trades at once against the levels it crosses and pays the taker fee. **Position limit:** checked when the quote goes live.
- **What it can't model:** market impact. Our quotes are not in the real book, so nobody reacts to them, and the liquidity our fills would have taken stays there for others.

By default the script starts its own `exchange_server --feed`, sends the simulator's order flow to it over TCP ([`order_entry.py`](python/paper/order_entry.py)), and uses the step number as the clock, so the results can be compared with the backtest on the same seed. `--listen PORT` only listens, with wall-clock time and `--latency-ms`, for a feed someone else is driving. That is the mode a real public feed would plug into later.

Default market maker, fees and 2-step latency, 20,000 steps per run, seeds 1–5 (simulated order flow):

| Market | Backtest net P&L ($) | Paper, re-send quotes every step ($) | Paper, keep queue place ($) |
|---|---|---|---|
| calm | 90.2 to 105.7 (avg 98.4) | 104.2 to 119.5 (avg 112.8) | 109.1 to 120.5 (avg 115.0) |
| fast | 1.8 to 22.4 (avg 13.4) | −3.1 to 23.9 (avg 12.3) | 25.5 to 36.9 (avg 32.1) |

- **The fill model agrees with the backtest in the fast market** when the paper trader behaves like the backtest (cancel and re-send both quotes every step): average $12.3 vs $13.4, each seed within $5. In the calm market paper is about $14 higher, most likely market impact: in the backtest, our resting quotes take incoming orders that would otherwise have hit other traders, which changes the book everyone else sees.
- **Keeping a quote's place in the queue** while its price doesn't change is worth a lot in the fast market (avg $12.3 → $32.1 on paper). The backtest now tests this with real orders ([above](#keeping-a-quotes-place-in-the-queue)): $13.5 → $26.5 out of sample, a smaller but still large gain.
- No packets were lost in any run (about 155,000-160,000 packets each). Each 20,000-step run takes about 7 s, almost all of it Python sending ~100,000 orders over TCP one at a time.

**Paper results are not live results.** The order flow is still simulated, the fills are a model, and with no market impact paper trading usually looks better than reality. Nothing here guarantees live profits.

## Live web view

```
browser ──polls /api/state 4× a second──► server.py ──► simulator + market maker ──► C++ OrderBook
        ──POST /api/order──────────────►
```

- [`server.py`](python/web/server.py) uses only the Python standard library (`http.server`), so there's nothing extra to install. A background thread runs the simulator and the market maker at 100 steps per second, and a lock stops the simulation and web requests from touching the book at the same time.
- The page ([`index.html`](python/web/static/index.html), [`app.js`](python/web/static/app.js)) is plain HTML and JavaScript with no frameworks. It shows the top 10 price levels on each side, the latest trades (tagged when the market maker or you took part), the market maker's live position and P&L, and a histogram of how long each order book call takes.
- **You can trade too.** The order form sends limit or market orders straight into the same book.
- The call times are measured from Python, so they include roughly half a microsecond of Python-to-C++ overhead on top of the matching itself. The pure C++ numbers are in [BENCHMARKS.md](BENCHMARKS.md).

## How we know it's correct

- **Unit tests** ([`order_book_test.cpp`](cpp/tests/order_book_test.cpp)) cover each rule on its own: priority, partial fills, sweeping several levels, and cancels.
- **Randomized comparison** (limit orders, market orders and cancels) ([`random_compare_test.cpp`](cpp/tests/random_compare_test.cpp)): a slow [reference book](cpp/tests/reference_book.hpp) that just scans a flat list is easy to check by eye. The test sends 100,000 random orders and cancels to both books and checks they agree after every step. If the real book swapped "oldest first" for "newest first", this test would catch it within a few dozen steps.
- **Replay test** ([`engine_test.cpp`](cpp/tests/engine_test.cpp)) records 20,000 random events, replays them into a fresh engine, and checks that the trades and the final book are identical.
- **Network tests** ([`tcp_test.cpp`](cpp/tests/tcp_test.cpp)) start a real server on a random local port, talk to it with the client, and check every response and the final book, in every blocking/busy-poll combination. A 2,000-request busy-poll test checks each response against the engine called directly.
- **Market-data tests** ([`market_data_test.cpp`](cpp/tests/market_data_test.cpp)) check the messages for each kind of request, that requests which change nothing send nothing, packet splitting and duplicates, that a lost packet is reported, and, after every step of 3 x 20,000 random requests, that the book rebuilt from the feed equals the engine's book. Over real sockets, a listener rebuilds the server's book in both server modes.
- **Price ladder tests** ([`price_ladder_test.cpp`](cpp/tests/price_ladder_test.cpp)) check growth, the price band, the bitmap search at the edges of 64-bit words, and 20,000 random fills and empties over ± 20,000 ticks against a `std::set`.
- **Queue tests** ([`spsc_queue_test.cpp`](cpp/tests/spsc_queue_test.cpp)) check first-in-first-out order, full and empty, wrap-around, and run a real producer and consumer thread through a tiny queue (2,000,000 numbers in order; 500,000 structs never seen half-written). They also pass under ThreadSanitizer (`-fsanitize=thread`), which reports data races.
- **Python tests** ([`test_python.py`](python/tests/test_python.py)) check the bindings, that the simulator repeats exactly for a given seed, the market maker's cash, inventory and fee accounting on hand-worked examples, the position limit under latency, and the Sharpe and drawdown formulas.
- **Paper trading tests** ([`test_paper.py`](python/tests/test_paper.py)) check packet decoding, gaps and duplicates, each fill rule on hand-worked examples (queue ahead, cancels, trade through, crossing orders, taker fills, latency, position limit), and run a real server: the book rebuilt from the feed in Python must equal an in-process book fed the same orders.
- **Web tests** ([`test_web.py`](python/tests/test_web.py)) check the ladder ordering, that the book stays a steady size, order validation, and the real HTTP endpoints.
- **CI** runs every test with GCC, with Clang, and under AddressSanitizer and UndefinedBehaviorSanitizer, which catch memory bugs.

## Performance

See [BENCHMARKS.md](BENCHMARKS.md). On a shared cloud VM, the current median is **~47 ns per operation** (including ~22 ns to read the clock), p99 is **~164 ns**, and the book makes **no heap allocations** while trading. A full round trip over TCP takes **~28 µs** with blocking sockets and **~3-7 µs** with busy-polling, and almost all of that is the operating system, not the matching. Handing a message to another thread through the lock-free queue takes a few hundred nanoseconds. With the engine on its own thread and pipelined requests, one TCP connection carries **~4-5 million requests/s**, and about the same with the UDP market-data feed on.

We report percentiles, not averages. In trading the slow outliers matter most, because the one slow order is the one that misses the trade.

## Layout

```
cpp/include/exchange/   headers (types, order book, event log, matching engine, wire format, TCP, market data, SPSC queue, CPU pinning)
cpp/src/                implementation
cpp/tests/              unit tests, reference book, randomized comparison test
cpp/bench/              Google Benchmark, latency percentile tool, thread hand-off benchmark
cpp/tools/              exchange_server, load_client, feed_client, record_session, replay_session
python/bindings/        pybind11 module exposing the order book
python/sim/             market simulator
python/backtest/        market-making strategy, backtest with costs, risk metrics
python/web/             live web view (server + one static page)
python/tests/           Python tests (standard-library unittest)
.github/workflows/      CI
```
