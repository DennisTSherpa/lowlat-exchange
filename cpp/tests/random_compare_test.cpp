// Feeds the same random stream of orders and cancels to the real OrderBook
// and to the slow ReferenceBook, and checks they agree after every step.
// If the fast book ever has a bug, this test finds an input that shows it.

#include <gtest/gtest.h>

#include <functional>
#include <random>
#include <set>
#include <vector>

#include "exchange/order_book.hpp"
#include "reference_book.hpp"

namespace exchange {
namespace {

// The book's prices come from `next_price`. All prices used are remembered
// so the test can check volume and depth at each of them.
void run_random_session(std::uint32_t seed, int steps, std::size_t expected_orders,
                        const std::function<Price(std::mt19937&)>& next_price) {
    std::mt19937 rng(seed);
    std::uniform_int_distribution<Quantity> quantity(1, 20);
    std::uniform_int_distribution<int> percent(0, 99);

    OrderBook book(expected_orders);
    testing::ReferenceBook reference;
    std::vector<OrderId> ids_used;
    OrderId next_id = 1;
    // The fast book uses the reusable-buffer API, the same way the server
    // and the latency benchmark call it.
    std::vector<Trade> trades;
    std::set<Price> prices_used;

    for (int step = 0; step < steps; ++step) {
        SCOPED_TRACE("seed " + std::to_string(seed) + ", step " + std::to_string(step));

        int roll = percent(rng);
        if (roll < 30 && !ids_used.empty()) {
            // Cancel some earlier id; it may already be filled or cancelled.
            std::uniform_int_distribution<std::size_t> pick(0, ids_used.size() - 1);
            OrderId id = ids_used[pick(rng)];
            ASSERT_EQ(book.cancel(id), reference.cancel(id));
        } else if (roll < 40) {
            Side side = percent(rng) < 50 ? Side::Buy : Side::Sell;
            Order order{next_id++, side, 0, quantity(rng)};
            trades.clear();
            book.add_market(order, trades);
            ASSERT_EQ(trades, reference.add_market(order));
        } else {
            Side side = percent(rng) < 50 ? Side::Buy : Side::Sell;
            Order order{next_id++, side, next_price(rng), quantity(rng)};
            prices_used.insert(order.price);
            ids_used.push_back(order.id);
            trades.clear();
            book.add_limit(order, trades);
            ASSERT_EQ(trades, reference.add_limit(order));
        }

        ASSERT_EQ(book.best_bid(), reference.best_bid());
        ASSERT_EQ(book.best_ask(), reference.best_ask());
        ASSERT_EQ(book.order_count(), reference.order_count());
        // Volume at every price, and the top 10 levels of the ladder.
        std::vector<std::pair<Price, Quantity>> bids, asks;
        for (Price p : prices_used) {
            Quantity buy = reference.volume_at(Side::Buy, p);
            Quantity sell = reference.volume_at(Side::Sell, p);
            ASSERT_EQ(book.volume_at(Side::Buy, p), buy);
            ASSERT_EQ(book.volume_at(Side::Sell, p), sell);
            if (buy > 0) bids.insert(bids.begin(), {p, buy});  // highest first
            if (sell > 0) asks.push_back({p, sell});           // lowest first
        }
        if (bids.size() > 10) bids.resize(10);
        if (asks.size() > 10) asks.resize(10);
        ASSERT_EQ(book.depth(Side::Buy, 10), bids);
        ASSERT_EQ(book.depth(Side::Sell, 10), asks);
    }
}

// A narrow price range makes orders cross often, which is where bugs hide.
Price narrow_price(std::mt19937& rng) {
    return std::uniform_int_distribution<Price>(95, 105)(rng);
}

void run_random_session(std::uint32_t seed, int steps, std::size_t expected_orders = 1'000'000) {
    run_random_session(seed, steps, expected_orders, narrow_price);
}

TEST(RandomCompare, MatchesReferenceBook) {
    for (std::uint32_t seed = 1; seed <= 50; ++seed) {
        run_random_session(seed, 2000);
    }
}

// Same check with room for only 4 orders reserved, so the order pool has to
// grow past its reservation and reuses freed slots all the time.
TEST(RandomCompare, MatchesReferenceBookWithTinyOrderPool) {
    for (std::uint32_t seed = 1; seed <= 20; ++seed) {
        run_random_session(seed, 2000, 4);
    }
}

// Prices mostly near 100,000, but 5% of orders land up to 60,000 ticks away
// on either side. The price ladder starts with a 4,096-tick window, so it
// must grow down and up, and move its window when a side is empty. Far
// orders also leave big gaps for the best-price walk to step over.
TEST(RandomCompare, MatchesReferenceBookWithFarPrices) {
    auto wide_price = [](std::mt19937& rng) -> Price {
        if (std::uniform_int_distribution<int>(0, 99)(rng) < 5) {
            return std::uniform_int_distribution<Price>(40'000, 160'000)(rng);
        }
        return std::uniform_int_distribution<Price>(99'995, 100'005)(rng);
    };
    for (std::uint32_t seed = 1; seed <= 20; ++seed) {
        run_random_session(seed, 2000, 1'000'000, wide_price);
    }
}

}  // namespace
}  // namespace exchange
