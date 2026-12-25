// Compares three ways to hand a message from one thread to another:
//
//   1. mutex + condition variable: the receiver sleeps until notified (the
//      textbook blocking queue).
//   2. mutex + spinning: the receiver never sleeps, it keeps locking the
//      queue to check for work.
//   3. lock-free SPSC queue (spsc_queue.hpp), receiver spinning.
//
// Round trip ("ping-pong"): thread A sends a number to thread B over one
// queue, B sends it straight back over a second queue, and A times how long
// until it returns. A round trip is two hand-offs, so one hand-off takes
// about half. Throughput: A pushes N items as fast as it can, B pops them.
//
// Usage: ./queue_latency [round_trips] [core_a core_b]
// With cores given, the two threads are pinned to them (Linux only). Pin to
// two different physical cores for stable numbers.

#include <pthread.h>
#include <sched.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "exchange/spsc_queue.hpp"

using Clock = std::chrono::steady_clock;
constexpr std::size_t kCapacity = 1024;

// --- The two mutex-based queues, written as simply as possible --------------
// Both use the same fixed ring buffer as the SPSC queue, so the only
// difference being measured is how the threads coordinate.

class MutexQueue {
public:
    bool try_push(std::uint64_t v) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (count_ == kCapacity) return false;
        slots_[(head_ + count_) % kCapacity] = v;
        ++count_;
        return true;
    }
    bool try_pop(std::uint64_t& out) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (count_ == 0) return false;
        out = slots_[head_];
        head_ = (head_ + 1) % kCapacity;
        --count_;
        return true;
    }

private:
    std::mutex mutex_;
    std::uint64_t slots_[kCapacity];
    std::size_t head_ = 0, count_ = 0;
};

class BlockingQueue {
public:
    void push(std::uint64_t v) {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            not_full_.wait(lock, [&] { return count_ < kCapacity; });
            slots_[(head_ + count_) % kCapacity] = v;
            ++count_;
        }
        not_empty_.notify_one();
    }
    std::uint64_t pop() {
        std::uint64_t v;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            not_empty_.wait(lock, [&] { return count_ > 0; });
            v = slots_[head_];
            head_ = (head_ + 1) % kCapacity;
            --count_;
        }
        not_full_.notify_one();
        return v;
    }

private:
    std::mutex mutex_;
    std::condition_variable not_empty_, not_full_;
    std::uint64_t slots_[kCapacity];
    std::size_t head_ = 0, count_ = 0;
};

// One "send" and "receive" for each kind, so the benchmark code is shared.
template <typename Q>
void send(Q& q, std::uint64_t v) {
    while (!q.try_push(v)) {
    }
}
template <typename Q>
std::uint64_t receive(Q& q) {
    std::uint64_t v = 0;
    while (!q.try_pop(v)) {
    }
    return v;
}
void send(BlockingQueue& q, std::uint64_t v) { q.push(v); }
std::uint64_t receive(BlockingQueue& q) { return q.pop(); }

using LockFree = exchange::SpscQueue<std::uint64_t, kCapacity>;

// --- Measurement -------------------------------------------------------------

int g_core_a = -1, g_core_b = -1;

void pin_to_core(int core) {
    if (core < 0) return;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
    if (pthread_setaffinity_np(pthread_self(), sizeof(set), &set) != 0)
        std::fprintf(stderr, "warning: could not pin to core %d\n", core);
}

long long percentile(const std::vector<long long>& sorted, double p) {
    return sorted[static_cast<std::size_t>(p / 100.0 * double(sorted.size() - 1))];
}

template <typename Q>
void run(const char* name, std::size_t round_trips) {
    // The first 10% are warm-up and not recorded.
    const std::size_t warmup = round_trips / 10;
    std::vector<long long> nanos;
    nanos.reserve(round_trips);

    {
        auto to_b = std::make_unique<Q>();
        auto to_a = std::make_unique<Q>();
        std::thread b([&] {
            pin_to_core(g_core_b);
            for (std::size_t i = 0; i < warmup + round_trips; ++i) send(*to_a, receive(*to_b));
        });
        pin_to_core(g_core_a);
        for (std::size_t i = 0; i < warmup + round_trips; ++i) {
            auto start = Clock::now();
            send(*to_b, i);
            std::uint64_t back = receive(*to_a);
            auto end = Clock::now();
            if (back != i) std::fprintf(stderr, "error: sent %zu, got %llu back\n", i,
                                        static_cast<unsigned long long>(back));
            if (i >= warmup)
                nanos.push_back(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
        }
        b.join();
    }

    // One-way throughput.
    const std::uint64_t items = 10'000'000;
    double million_per_second = 0;
    {
        auto q = std::make_unique<Q>();
        std::uint64_t sum = 0;
        std::thread consumer([&] {
            pin_to_core(g_core_b);
            for (std::uint64_t i = 0; i < items; ++i) sum += receive(*q);
        });
        pin_to_core(g_core_a);
        auto start = Clock::now();
        for (std::uint64_t i = 0; i < items; ++i) send(*q, i);
        consumer.join();
        double seconds = std::chrono::duration<double>(Clock::now() - start).count();
        million_per_second = double(items) / seconds / 1e6;
        if (sum != items * (items - 1) / 2) std::fprintf(stderr, "error: lost items\n");
    }

    std::sort(nanos.begin(), nanos.end());
    std::printf("| %-26s | %lld ns | %lld ns | %lld ns | %lld ns | %.1f M/s |\n", name,
                percentile(nanos, 50), percentile(nanos, 99), percentile(nanos, 99.9),
                nanos.back(), million_per_second);
    std::fflush(stdout);
}

int main(int argc, char** argv) {
    std::size_t round_trips = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 1'000'000;
    if (argc > 3) {
        g_core_a = std::atoi(argv[2]);
        g_core_b = std::atoi(argv[3]);
    }
    std::printf("round trips: %zu, threads pinned: %s\n\n", round_trips,
                g_core_a >= 0 ? "yes" : "no");
    std::printf("| queue                      | round trip p50 | p99 | p99.9 | max | one-way throughput |\n");
    std::printf("|----------------------------|-----|-----|-------|-----|------|\n");
    // The blocking queue is slow (each hand-off wakes a sleeping thread), so
    // it gets a tenth of the round trips to keep the run short.
    run<BlockingQueue>("mutex + condition variable", std::max<std::size_t>(round_trips / 10, 1000));
    run<MutexQueue>("mutex + spinning", round_trips);
    run<LockFree>("lock-free SPSC", round_trips);
    return 0;
}
