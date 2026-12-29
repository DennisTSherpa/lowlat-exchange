// Google Benchmark microbenchmarks: average throughput of the order book.
// For the latency distribution (p50 / p99 / p99.9), see latency.cpp.

#include <benchmark/benchmark.h>

#include <optional>

#include "exchange/order_book.hpp"
#include "workload.hpp"

namespace exchange::bench {
namespace {

// Adds orders that never cross, so this measures resting an order only.
void BM_AddNonCrossing(benchmark::State& state) {
    for (auto _ : state) {
        // Building and destroying the book is not what we're measuring,
        // so both happen with the timer paused.
        state.PauseTiming();
        std::optional<OrderBook> book;
        book.emplace();
        state.ResumeTiming();
        for (OrderId id = 1; id <= 1000; ++id) {
            Side side = id % 2 ? Side::Buy : Side::Sell;
            Price price = side == Side::Buy ? 9'900 + Price(id % 50) : 10'100 + Price(id % 50);
            benchmark::DoNotOptimize(book->add_limit({id, side, price, 10}));
        }
        state.PauseTiming();
        book.reset();
        state.ResumeTiming();
    }
    state.SetItemsProcessed(state.iterations() * 1000);
}
BENCHMARK(BM_AddNonCrossing);

// A realistic mix of adds that rest, adds that trade, and cancels.
// The argument is the price band (mid +/- ticks): 50 is a dense book,
// 20000 a sparse one with big gaps between price levels.
void BM_MixedWorkload(benchmark::State& state) {
    const auto actions = make_workload(100'000, 42, state.range(0));
    for (auto _ : state) {
        // Building and destroying the book is not what we're measuring,
        // so both happen with the timer paused.
        state.PauseTiming();
        std::optional<OrderBook> book;
        book.emplace();
        std::vector<Trade> trades;  // reused for every order
        trades.reserve(64);
        state.ResumeTiming();
        for (const Action& action : actions) {
            if (action.is_cancel) {
                benchmark::DoNotOptimize(book->cancel(action.order.id));
            } else {
                trades.clear();
                book->add_limit(action.order, trades);
                benchmark::DoNotOptimize(trades.data());
            }
        }
        state.PauseTiming();
        book.reset();
        state.ResumeTiming();
    }
    state.SetItemsProcessed(state.iterations() * std::int64_t(actions.size()));
}
BENCHMARK(BM_MixedWorkload)->Arg(50)->Arg(20'000)->Unit(benchmark::kMillisecond);

}  // namespace
}  // namespace exchange::bench

BENCHMARK_MAIN();
