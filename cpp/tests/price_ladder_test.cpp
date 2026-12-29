#include <gtest/gtest.h>

#include <algorithm>
#include <iterator>
#include <random>
#include <set>
#include <vector>

#include "exchange/order_book.hpp"
#include "exchange/price_ladder.hpp"

namespace exchange {
namespace {

using Level = PriceLadder::Level;

// Puts a fake order (slot 0) at `price` and tells the ladder.
void fill(PriceLadder& ladder, Price price) {
    Level* level = ladder.make_room(price);
    ASSERT_NE(level, nullptr);
    level->head = level->tail = 0;
    ladder.on_filled(price);
}

void empty_level(PriceLadder& ladder, Price price) {
    Level* level = ladder.find(price);
    ASSERT_NE(level, nullptr);
    *level = Level{};
    ladder.on_emptied(price);
}

std::vector<Price> prices(const PriceLadder& ladder) {
    std::vector<Price> out;
    ladder.for_each_level(100, [&](Price p, const Level&) { out.push_back(p); });
    return out;
}

TEST(PriceLadder, TracksBestBidAcrossGaps) {
    PriceLadder bids(true, 8);  // tiny window so it has to grow
    fill(bids, 100);
    fill(bids, 90);
    fill(bids, 130);  // above the window: grows upward
    fill(bids, 40);   // below the window: grows downward
    EXPECT_EQ(bids.best(), 130);
    EXPECT_EQ(prices(bids), (std::vector<Price>{130, 100, 90, 40}));

    empty_level(bids, 130);
    EXPECT_EQ(bids.best(), 100);
    empty_level(bids, 90);  // not the best: best stays
    EXPECT_EQ(bids.best(), 100);
    empty_level(bids, 100);
    EXPECT_EQ(bids.best(), 40);  // walked over a 60-tick gap
    empty_level(bids, 40);
    EXPECT_TRUE(bids.empty());
}

TEST(PriceLadder, TracksBestAskAndNegativePrices) {
    PriceLadder asks(false, 4);
    fill(asks, -5);
    fill(asks, 7);
    fill(asks, -20);
    EXPECT_EQ(asks.best(), -20);
    EXPECT_EQ(prices(asks), (std::vector<Price>{-20, -5, 7}));
    empty_level(asks, -20);
    EXPECT_EQ(asks.best(), -5);
}

// The bitmap search must land on the right level when the next one is in
// the same 64-bit word, the next word, or many words away, including the
// first and last bit of a word.
TEST(PriceLadder, FindsNextLevelAcrossWordBoundaries) {
    PriceLadder bids(true, 1024);
    PriceLadder asks(false, 1024);
    // With 1024 levels centred on the first price (1000), base is 488, so
    // these prices sit at bits 0, 1, 63, 64, 127, 128 and 1023.
    const std::vector<Price> ps = {488, 489, 551, 552, 615, 616, 1511};
    // A first fill centres each window on 1000; then empty it again.
    fill(bids, 1000);
    empty_level(bids, 1000);
    fill(asks, 1000);
    empty_level(asks, 1000);
    for (Price p : ps) {
        fill(bids, p);
        fill(asks, p);
    }
    EXPECT_EQ(prices(bids), (std::vector<Price>{1511, 616, 615, 552, 551, 489, 488}));
    EXPECT_EQ(prices(asks), (std::vector<Price>{488, 489, 551, 552, 615, 616, 1511}));
    for (auto it = ps.rbegin(); it != ps.rend(); ++it) {
        EXPECT_EQ(bids.best(), *it);
        empty_level(bids, *it);
    }
    for (Price p : ps) {
        EXPECT_EQ(asks.best(), p);
        empty_level(asks, p);
    }
    EXPECT_TRUE(bids.empty());
    EXPECT_TRUE(asks.empty());
}

// Random fills and empties over a wide, sparse price range, checked against
// a std::set of non-empty prices after every step. A small first window
// makes the ladder grow (and rebuild its bitmap) many times.
TEST(PriceLadder, RandomizedAgainstSet) {
    for (bool higher_is_better : {true, false}) {
        PriceLadder ladder(higher_is_better, 16);
        std::set<Price> live;
        std::mt19937 rng(7);
        std::uniform_int_distribution<Price> price(-20'000, 20'000);
        for (int step = 0; step < 20'000; ++step) {
            if (live.empty() || rng() % 2 == 0) {
                const Price p = price(rng);
                if (live.insert(p).second) fill(ladder, p);
            } else {
                // Empty the best level half the time, a random one otherwise.
                auto it = live.begin();
                if (rng() % 2 == 0) {
                    it = higher_is_better ? std::prev(live.end()) : live.begin();
                } else {
                    std::advance(it, rng() % live.size());
                }
                empty_level(ladder, *it);
                live.erase(it);
            }
            ASSERT_EQ(ladder.level_count(), live.size());
            if (!live.empty()) {
                ASSERT_EQ(ladder.best(), higher_is_better ? *live.rbegin() : *live.begin());
            }
        }
        // Full walk of every level, best first.
        std::vector<Price> expected(live.begin(), live.end());
        if (higher_is_better) std::reverse(expected.begin(), expected.end());
        std::vector<Price> walked;
        ladder.for_each_level(live.size(), [&](Price p, const Level&) { walked.push_back(p); });
        EXPECT_EQ(walked, expected);
    }
}

TEST(PriceLadder, EmptySideMovesWindowInsteadOfGrowing) {
    PriceLadder asks(false, 16);
    fill(asks, 1'000);
    empty_level(asks, 1'000);
    // Far away, but the side is empty, so the window simply moves there.
    fill(asks, 3'000'000'000);
    EXPECT_EQ(asks.best(), 3'000'000'000);
    EXPECT_EQ(asks.find(1'000), nullptr);
}

TEST(PriceLadder, RefusesPricesBeyondTheBand) {
    PriceLadder bids(true, 16);
    fill(bids, 1'000);
    // The band is measured from the edge of the current window, so these
    // checks keep well clear of the exact limit.
    EXPECT_EQ(bids.make_room(1'000 + PriceLadder::kMaxLevels), nullptr);
    EXPECT_EQ(bids.make_room(1'000 - PriceLadder::kMaxLevels), nullptr);
    EXPECT_NE(bids.make_room(1'000 + PriceLadder::kMaxLevels / 2), nullptr);
    EXPECT_EQ(bids.make_room(PriceLadder::kMaxAbsPrice + 1), nullptr);
    EXPECT_EQ(bids.best(), 1'000);
}

TEST(OrderBookPriceBand, IgnoresOrderTooFarFromItsSide) {
    OrderBook book;
    book.add_limit(Order{1, Side::Buy, 10'000, 5});
    book.add_limit(Order{2, Side::Sell, 10'010, 5});
    // A sell this far below every bid would cross, but it is outside the
    // band of the sell side's window, so it is ignored entirely: no trade.
    const Price far = 10'010 - PriceLadder::kMaxLevels - 1;
    EXPECT_TRUE(book.add_limit(Order{3, Side::Sell, far, 5}).empty());
    EXPECT_FALSE(book.has_order(3));
    EXPECT_EQ(book.volume_at(Side::Buy, 10'000), 5u);
    // Far prices are fine on a side that has nothing resting.
    book.cancel(2);
    book.add_limit(Order{4, Side::Sell, 9'000'000'000, 1});
    EXPECT_EQ(book.best_ask(), 9'000'000'000);
}

}  // namespace
}  // namespace exchange
