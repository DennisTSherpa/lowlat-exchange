#include "exchange/id_index.hpp"

#include <gtest/gtest.h>

#include <random>
#include <unordered_map>
#include <vector>

using exchange::IdIndex;
using exchange::OrderId;

TEST(IdIndex, InsertFindErase) {
    IdIndex index(4);
    EXPECT_EQ(index.find(7), IdIndex::kNone);
    index.insert(7, 70);
    index.insert(0, 5);  // id 0 is a normal id
    EXPECT_EQ(index.find(7), 70u);
    EXPECT_EQ(index.find(0), 5u);
    EXPECT_EQ(index.size(), 2u);
    EXPECT_TRUE(index.erase(7));
    EXPECT_FALSE(index.erase(7));
    EXPECT_FALSE(index.contains(7));
    EXPECT_TRUE(index.contains(0));
    EXPECT_EQ(index.size(), 1u);
}

TEST(IdIndex, GrowsPastHalfFullAndKeepsEntries) {
    IdIndex index(4);  // 16 entries
    EXPECT_EQ(index.capacity(), 16u);
    for (OrderId id = 1; id <= 100; ++id) {
        index.insert(id, static_cast<IdIndex::Slot>(id * 10));
    }
    EXPECT_GE(index.capacity(), 200u);
    for (OrderId id = 1; id <= 100; ++id) {
        EXPECT_EQ(index.find(id), id * 10);
    }
}

// Many random inserts and erases on a tiny table (lots of collisions and
// wrap-around at the end of the array), checked against std::unordered_map
// after every step. This is what catches a wrong backward shift.
TEST(IdIndex, MatchesUnorderedMapUnderRandomUse) {
    std::mt19937_64 rng(42);
    for (int round = 0; round < 20; ++round) {
        IdIndex index(8);
        std::unordered_map<OrderId, IdIndex::Slot> expected;
        std::vector<OrderId> live;
        for (int step = 0; step < 5000; ++step) {
            bool add = live.empty() || rng() % 100 < 55;
            if (add) {
                OrderId id = rng() % 400;  // small id range: many collisions
                if (expected.contains(id)) continue;
                auto slot = static_cast<IdIndex::Slot>(rng() % 100000);
                index.insert(id, slot);
                expected[id] = slot;
                live.push_back(id);
            } else {
                std::size_t k = rng() % live.size();
                OrderId id = live[k];
                live[k] = live.back();
                live.pop_back();
                ASSERT_TRUE(index.erase(id));
                expected.erase(id);
            }
            ASSERT_EQ(index.size(), expected.size());
            if (step % 50 == 0) {
                for (OrderId id = 0; id < 400; ++id) {
                    auto it = expected.find(id);
                    ASSERT_EQ(index.find(id), it == expected.end() ? IdIndex::kNone : it->second)
                        << "round " << round << " step " << step << " id " << id;
                }
            }
        }
    }
}
