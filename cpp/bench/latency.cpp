// Measures how long each single order book operation takes and prints
// percentiles. In trading, the slow outliers (p99, p99.9) matter more than
// the average, because the one slow order is the one that misses the trade.
//
// Usage: ./latency [number_of_actions] [half_band]
//   half_band: prices are within this many ticks of the mid (default 50).
//   A wide band such as 20000 makes a sparse book with big price gaps.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <vector>

#include "exchange/order_book.hpp"
#include "workload.hpp"

using namespace exchange;
using Clock = std::chrono::steady_clock;

// Count every heap allocation in the program by replacing the global
// operator new. Asking the system allocator for memory is slow and its
// time varies, so a fast hot path should allocate as rarely as possible.
static std::size_t g_allocations = 0;

// noinline: if GCC inlines this into vector code it warns falsely
// (-Wstringop-overflow) about the malloc result.
[[gnu::noinline]] void* operator new(std::size_t size) {
    ++g_allocations;
    if (void* p = std::malloc(size == 0 ? 1 : size)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

// Requests with an explicit alignment (std::pmr containers make them) go
// through these versions instead. Count them too.
[[gnu::noinline]] void* operator new(std::size_t size, std::align_val_t align) {
    ++g_allocations;
    std::size_t a = static_cast<std::size_t>(align);
    std::size_t rounded = (size + a - 1) / a * a;  // aligned_alloc needs a multiple of a
    if (void* p = std::aligned_alloc(a, rounded == 0 ? a : rounded)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }

namespace {

long long percentile(const std::vector<long long>& sorted, double p) {
    std::size_t index = static_cast<std::size_t>(p / 100.0 * double(sorted.size() - 1));
    return sorted[index];
}

// How long reading the clock itself takes; it is included in every sample.
long long clock_overhead_ns() {
    std::vector<long long> samples(100'000);
    for (auto& s : samples) {
        auto a = Clock::now();
        auto b = Clock::now();
        s = std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count();
    }
    std::sort(samples.begin(), samples.end());
    return percentile(samples, 50);
}

}  // namespace

int main(int argc, char** argv) {
    std::size_t count = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 1'000'000;
    const Price half_band = argc > 2 ? std::strtoll(argv[2], nullptr, 10) : 50;
    const auto actions = bench::make_workload(count, 42, half_band);

    OrderBook book;
    std::vector<long long> nanos;
    nanos.reserve(actions.size());
    std::size_t trades = 0;
    // One trade buffer, reused for every order. clear() keeps its memory.
    std::vector<Trade> trade_buffer;
    trade_buffer.reserve(64);
    const std::size_t allocations_before = g_allocations;

    for (const auto& action : actions) {
        auto start = Clock::now();
        if (action.is_cancel) {
            book.cancel(action.order.id);
        } else {
            trade_buffer.clear();
            book.add_limit(action.order, trade_buffer);
            trades += trade_buffer.size();
        }
        auto end = Clock::now();
        nanos.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
    }

    const std::size_t allocations = g_allocations - allocations_before;

    std::sort(nanos.begin(), nanos.end());
    std::printf("price band: mid +/- %lld ticks\n", static_cast<long long>(half_band));
    std::printf("actions: %zu  trades: %zu  resting at end: %zu\n", actions.size(), trades,
                book.order_count());
    std::printf("heap allocations during the run: %zu (%.2f per action)\n", allocations,
                double(allocations) / double(actions.size()));
    std::printf("clock overhead (included below): ~%lld ns\n\n", clock_overhead_ns());
    std::printf("| p50 | p90 | p99 | p99.9 | max |\n");
    std::printf("|-----|-----|-----|-------|-----|\n");
    std::printf("| %lld ns | %lld ns | %lld ns | %lld ns | %lld ns |\n", percentile(nanos, 50),
                percentile(nanos, 90), percentile(nanos, 99), percentile(nanos, 99.9),
                nanos.back());
    return 0;
}
