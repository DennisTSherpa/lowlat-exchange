#include <cstdint>
#include <memory>
#include <thread>

#include <gtest/gtest.h>

#include "exchange/spsc_queue.hpp"

using exchange::SpscQueue;

TEST(SpscQueue, StartsEmpty) {
    SpscQueue<int, 4> q;
    int out = -1;
    EXPECT_EQ(q.size(), 0u);
    EXPECT_FALSE(q.try_pop(out));
    EXPECT_EQ(out, -1);
}

TEST(SpscQueue, FirstInFirstOutAndFull) {
    SpscQueue<int, 4> q;
    for (int i = 0; i < 4; ++i) EXPECT_TRUE(q.try_push(i));
    EXPECT_EQ(q.size(), 4u);
    EXPECT_FALSE(q.try_push(99));  // full
    int out = -1;
    for (int i = 0; i < 4; ++i) {
        ASSERT_TRUE(q.try_pop(out));
        EXPECT_EQ(out, i);
    }
    EXPECT_FALSE(q.try_pop(out));
}

TEST(SpscQueue, WrapsAroundManyTimes) {
    // Push and pop in uneven batches so the counters wrap past the array end
    // at every possible offset.
    SpscQueue<std::uint64_t, 8> q;
    std::uint64_t next_push = 0, next_pop = 0;
    for (int round = 0; round < 1000; ++round) {
        int pushes = 1 + round % 8;
        for (int i = 0; i < pushes && q.try_push(next_push); ++i) ++next_push;
        int pops = 1 + (round * 3) % 8;
        std::uint64_t out = 0;
        for (int i = 0; i < pops && q.try_pop(out); ++i) {
            ASSERT_EQ(out, next_pop);
            ++next_pop;
        }
        ASSERT_EQ(q.size(), next_push - next_pop);
        ASSERT_LE(q.size(), 8u);
    }
}

TEST(SpscQueue, TwoThreadsDeliverEveryItemInOrder) {
    // A real producer thread and consumer thread, with a small queue so both
    // the "full" and "empty" paths are hit constantly.
    constexpr std::uint64_t kItems = 2'000'000;
    auto q = std::make_unique<SpscQueue<std::uint64_t, 16>>();

    std::thread producer([&] {
        for (std::uint64_t i = 0; i < kItems; ++i) {
            while (!q->try_push(i)) {
            }
        }
    });

    std::uint64_t expected = 0;
    bool in_order = true;
    while (expected < kItems) {
        std::uint64_t value = 0;
        if (q->try_pop(value)) {
            if (value != expected) in_order = false;
            ++expected;
        }
    }
    producer.join();
    EXPECT_TRUE(in_order);
    EXPECT_EQ(q->size(), 0u);
}

struct Message {
    std::uint64_t id;
    std::int64_t price;
    std::uint32_t quantity;
    std::uint32_t check;  // id ^ quantity, to catch a half-written slot
};

TEST(SpscQueue, TwoThreadsNeverSeeHalfWrittenStructs) {
    constexpr std::uint64_t kItems = 500'000;
    auto q = std::make_unique<SpscQueue<Message, 64>>();

    std::thread producer([&] {
        for (std::uint64_t i = 0; i < kItems; ++i) {
            auto quantity = static_cast<std::uint32_t>(i * 7 + 1);
            Message m{i, static_cast<std::int64_t>(i) * 3, quantity,
                      static_cast<std::uint32_t>(i) ^ quantity};
            while (!q->try_push(m)) {
            }
        }
    });

    std::uint64_t received = 0, bad = 0;
    while (received < kItems) {
        Message m{};
        if (!q->try_pop(m)) continue;
        if (m.id != received || m.price != static_cast<std::int64_t>(received) * 3 ||
            m.check != (static_cast<std::uint32_t>(m.id) ^ m.quantity))
            ++bad;
        ++received;
    }
    producer.join();
    EXPECT_EQ(bad, 0u);
}
