#pragma once

// A single-producer, single-consumer (SPSC) queue with no locks.
//
// One thread pushes, one other thread pops. That is all a trading system
// usually needs between two stages (for example network thread -> matching
// thread), and with exactly one writer per index it can be done with two
// atomic counters instead of a mutex:
//
//   - The buffer is a fixed array of Capacity slots (a power of two), so
//     "index % Capacity" is "index & (Capacity - 1)" and nothing is ever
//     allocated after construction.
//   - head_ counts items popped; only the consumer writes it.
//   - tail_ counts items pushed; only the producer writes it.
//   - The queue holds tail_ - head_ items. It is empty when they are equal and
//     full when the difference is Capacity. The counters only grow; 64-bit
//     counters will not wrap in any realistic run.
//
// Memory ordering: the producer writes the slot, then stores tail_ with
// "release". The consumer loads tail_ with "acquire", so once it sees the new
// tail it is guaranteed to also see the slot's contents. The same pairing on
// head_ tells the producer a slot is free to reuse.
//
// Two details that make it fast:
//   - head_ and tail_ sit on separate 64-byte cache lines. Otherwise every
//     push by one core would invalidate the line the other core is reading
//     ("false sharing").
//   - Each side keeps a private copy of the other side's counter and only
//     re-reads the shared one when its copy says the queue looks full (or
//     empty). That avoids touching the other core's cache line on most calls.

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace exchange {

template <typename T, std::size_t Capacity>
class SpscQueue {
    static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0,
                  "Capacity must be a power of two");

public:
    // Producer only. Returns false (and copies nothing) if the queue is full.
    bool try_push(const T& value) {
        const std::uint64_t tail = tail_.load(std::memory_order_relaxed);
        if (tail - head_cache_ == Capacity) {
            head_cache_ = head_.load(std::memory_order_acquire);
            if (tail - head_cache_ == Capacity) return false;
        }
        slots_[tail & kMask] = value;
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    // Consumer only. Returns false (and leaves `out` alone) if the queue is empty.
    bool try_pop(T& out) {
        const std::uint64_t head = head_.load(std::memory_order_relaxed);
        if (head == tail_cache_) {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (head == tail_cache_) return false;
        }
        out = slots_[head & kMask];
        head_.store(head + 1, std::memory_order_release);
        return true;
    }

    // Approximate when the other thread is running; exact when it is not.
    std::size_t size() const {
        return static_cast<std::size_t>(tail_.load(std::memory_order_acquire) -
                                        head_.load(std::memory_order_acquire));
    }

    static constexpr std::size_t capacity() { return Capacity; }

private:
    static constexpr std::uint64_t kMask = Capacity - 1;

    // Consumer's line: its counter plus its private copy of tail_.
    alignas(64) std::atomic<std::uint64_t> head_{0};
    std::uint64_t tail_cache_ = 0;
    // Producer's line: its counter plus its private copy of head_.
    alignas(64) std::atomic<std::uint64_t> tail_{0};
    std::uint64_t head_cache_ = 0;
    // The slots start on their own line.
    alignas(64) T slots_[Capacity];
};

}  // namespace exchange
