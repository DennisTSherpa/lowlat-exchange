#include <gtest/gtest.h>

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
