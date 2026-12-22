#include "exchange/order_book.hpp"

#include <gtest/gtest.h>

namespace exchange {
namespace {

Order buy(OrderId id, Price price, Quantity qty) { return {id, Side::Buy, price, qty}; }
Order sell(OrderId id, Price price, Quantity qty) { return {id, Side::Sell, price, qty}; }

TEST(OrderBook, EmptyBookHasNoPrices) {
    OrderBook book;
    EXPECT_FALSE(book.best_bid());
    EXPECT_FALSE(book.best_ask());
    EXPECT_EQ(book.order_count(), 0u);
}

TEST(OrderBook, NonCrossingOrdersRest) {
    OrderBook book;
    EXPECT_TRUE(book.add_limit(buy(1, 99, 10)).empty());
    EXPECT_TRUE(book.add_limit(sell(2, 101, 5)).empty());
    EXPECT_EQ(book.best_bid(), 99);
    EXPECT_EQ(book.best_ask(), 101);
    EXPECT_EQ(book.volume_at(Side::Buy, 99), 10u);
    EXPECT_EQ(book.volume_at(Side::Sell, 101), 5u);
}

TEST(OrderBook, BestPriceIsHighestBidAndLowestAsk) {
    OrderBook book;
    book.add_limit(buy(1, 98, 1));
    book.add_limit(buy(2, 99, 1));
    book.add_limit(sell(3, 102, 1));
    book.add_limit(sell(4, 101, 1));
    EXPECT_EQ(book.best_bid(), 99);
    EXPECT_EQ(book.best_ask(), 101);
}

TEST(OrderBook, CrossingOrderTradesAtRestingPrice) {
    OrderBook book;
    book.add_limit(sell(1, 100, 10));
    auto trades = book.add_limit(buy(2, 105, 4));
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0], (Trade{1, 2, 100, 4}));  // maker's price, not 105
    EXPECT_EQ(book.volume_at(Side::Sell, 100), 6u);
    EXPECT_FALSE(book.best_bid());  // buy fully filled, nothing rests
}

TEST(OrderBook, SamePriceFillsOldestFirst) {
    OrderBook book;
    book.add_limit(sell(1, 100, 5));
    book.add_limit(sell(2, 100, 5));
    auto trades = book.add_limit(buy(3, 100, 7));
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[0], (Trade{1, 3, 100, 5}));
    EXPECT_EQ(trades[1], (Trade{2, 3, 100, 2}));
    EXPECT_EQ(book.volume_at(Side::Sell, 100), 3u);
}

TEST(OrderBook, SweepsSeveralLevelsThenRestsTheRest) {
    OrderBook book;
    book.add_limit(sell(1, 100, 2));
    book.add_limit(sell(2, 101, 2));
    book.add_limit(sell(3, 103, 2));
    auto trades = book.add_limit(buy(4, 102, 10));
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[0], (Trade{1, 4, 100, 2}));
    EXPECT_EQ(trades[1], (Trade{2, 4, 101, 2}));
    EXPECT_EQ(book.best_bid(), 102);  // 6 left over rests as a bid
    EXPECT_EQ(book.volume_at(Side::Buy, 102), 6u);
    EXPECT_EQ(book.best_ask(), 103);
}

TEST(OrderBook, CancelRemovesOrderAndEmptyLevel) {
    OrderBook book;
    book.add_limit(buy(1, 99, 10));
    book.add_limit(buy(2, 98, 10));
    EXPECT_TRUE(book.cancel(1));
    EXPECT_EQ(book.best_bid(), 98);
    EXPECT_FALSE(book.cancel(1));  // already gone
    EXPECT_FALSE(book.cancel(42));  // never existed
    EXPECT_EQ(book.order_count(), 1u);
}

TEST(OrderBook, CancelledOrderLosesItsPlaceInLine) {
    OrderBook book;
    book.add_limit(sell(1, 100, 5));
    book.add_limit(sell(2, 100, 5));
    book.cancel(1);
    auto trades = book.add_limit(buy(3, 100, 5));
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].maker_id, 2u);
}

// The orders at one price form a linked list inside the order pool. Removing
// the middle or the newest order must keep the others in arrival order.
TEST(OrderBook, CancelFromMiddleAndBackKeepsArrivalOrder) {
    OrderBook book;
    for (OrderId id = 1; id <= 4; ++id) book.add_limit(sell(id, 100, 1));
    EXPECT_TRUE(book.cancel(2));  // middle
    EXPECT_TRUE(book.cancel(4));  // newest
    EXPECT_EQ(book.volume_at(Side::Sell, 100), 2u);
    auto trades = book.add_limit(buy(5, 100, 2));
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[0].maker_id, 1u);
    EXPECT_EQ(trades[1].maker_id, 3u);
    EXPECT_EQ(book.order_count(), 0u);
}

// A slot freed by a fill or a cancel is reused by the next order. The new
// order must not inherit anything from the order that used the slot before.
TEST(OrderBook, ReusedPoolSlotsStartClean) {
    OrderBook book(2);  // tiny reservation: the pool has to grow and reuse
    for (OrderId round = 0; round < 100; ++round) {
        OrderId base = round * 10;
        book.add_limit(sell(base + 1, 100, 3));
        book.add_limit(sell(base + 2, 101, 3));
        book.add_limit(sell(base + 3, 100, 3));
        book.cancel(base + 1);
        auto trades = book.add_limit(buy(base + 4, 101, 6));  // takes 3 then 2
        ASSERT_EQ(trades.size(), 2u);
        EXPECT_EQ(trades[0].maker_id, base + 3);
        EXPECT_EQ(trades[1].maker_id, base + 2);
        ASSERT_EQ(book.order_count(), 0u);
    }
}

TEST(OrderBook, IgnoresZeroQuantityAndDuplicateIds) {
    OrderBook book;
    book.add_limit(buy(1, 99, 0));
    EXPECT_EQ(book.order_count(), 0u);
    book.add_limit(buy(2, 99, 5));
    book.add_limit(buy(2, 98, 5));
    EXPECT_EQ(book.order_count(), 1u);
    EXPECT_EQ(book.volume_at(Side::Buy, 98), 0u);
}

TEST(OrderBook, MarketOrderTakesBestPricesAtAnyPrice) {
    OrderBook book;
    book.add_limit(sell(1, 100, 5));
    book.add_limit(sell(2, 150, 5));
    auto trades = book.add_market(buy(3, 0, 8));  // price is ignored
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[0], (Trade{1, 3, 100, 5}));
    EXPECT_EQ(trades[1], (Trade{2, 3, 150, 3}));
    EXPECT_EQ(book.volume_at(Side::Sell, 150), 2u);
}

TEST(OrderBook, MarketOrderNeverRests) {
    OrderBook book;
    book.add_limit(buy(1, 99, 4));
    auto trades = book.add_market(sell(2, 0, 10));  // only 4 available
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0], (Trade{1, 2, 99, 4}));
    EXPECT_EQ(book.order_count(), 0u);  // the other 6 are dropped, not rested
    EXPECT_FALSE(book.best_ask());
}

TEST(OrderBook, MarketOrderIntoEmptyBookDoesNothing) {
    OrderBook book;
    EXPECT_TRUE(book.add_market(buy(1, 0, 10)).empty());
    EXPECT_EQ(book.order_count(), 0u);
}

TEST(OrderBook, DepthListsBestLevelsFirst) {
    OrderBook book;
    book.add_limit(buy(1, 98, 5));
    book.add_limit(buy(2, 99, 3));
    book.add_limit(buy(3, 99, 4));
    book.add_limit(buy(4, 97, 1));
    book.add_limit(sell(5, 101, 2));

    using Levels = std::vector<std::pair<Price, Quantity>>;
    EXPECT_EQ(book.depth(Side::Buy, 2), (Levels{{99, 7}, {98, 5}}));
    EXPECT_EQ(book.depth(Side::Buy, 10), (Levels{{99, 7}, {98, 5}, {97, 1}}));
    EXPECT_EQ(book.depth(Side::Sell, 10), (Levels{{101, 2}}));
    EXPECT_TRUE(OrderBook().depth(Side::Sell, 5).empty());
}

// The buffer versions append to what the caller passes in, so one vector
// can collect trades from several orders, and the convenience versions
// return exactly the same trades.
TEST(OrderBook, TradeBufferIsAppendedTo) {
    OrderBook book;
    book.add_limit(sell(1, 100, 5));
    book.add_limit(sell(2, 101, 5));

    std::vector<Trade> trades;
    book.add_limit(buy(3, 100, 2), trades);
    book.add_market(buy(4, 0, 6), trades);
    std::vector<Trade> expected{{1, 3, 100, 2}, {1, 4, 100, 3}, {2, 4, 101, 3}};
    EXPECT_EQ(trades, expected);

    OrderBook copy;
    copy.add_limit(sell(1, 100, 5));
    copy.add_limit(sell(2, 101, 5));
    EXPECT_EQ(copy.add_limit(buy(3, 100, 2)), std::vector<Trade>{expected[0]});
    EXPECT_EQ(copy.add_market(buy(4, 0, 6)), (std::vector<Trade>{expected[1], expected[2]}));
}

// clear() keeps the vector's memory, so a reused buffer stops growing once it
// is big enough: matching then never needs new memory for trades.
TEST(OrderBook, ReusedTradeBufferKeepsItsMemory) {
    OrderBook book;
    std::vector<Trade> trades;
    trades.reserve(8);
    const Trade* memory = trades.data();
    for (OrderId id = 1; id <= 1000; id += 2) {
        trades.clear();
        book.add_limit(sell(id, 100, 3), trades);
        book.add_limit(buy(id + 1, 100, 3), trades);
        ASSERT_EQ(trades.size(), 1u);
        ASSERT_EQ(trades.data(), memory);
    }
}

}  // namespace
}  // namespace exchange
