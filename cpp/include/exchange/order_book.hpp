#pragma once

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "exchange/id_index.hpp"
#include "exchange/price_ladder.hpp"
#include "exchange/types.hpp"

namespace exchange {

// A limit order book with price-time priority:
//   1. Better prices trade first (highest bid, lowest ask).
//   2. At the same price, the order that arrived first trades first.
//
// Built from three small hand-written pieces, each in one flat array:
//   - each side is a PriceLadder: an array with one level per price tick
//     (see price_ladder.hpp), and a level is a queue of orders,
//   - all orders live in one pre-allocated array (the "order pool"), and a
//     level is a doubly linked list threaded through that array by index,
//     so the oldest order at a price is the level's head,
//   - a flat hash table (IdIndex) from order id to its slot in the pool
//     makes cancel fast without searching.
//
// Why the pool: asking the system allocator (malloc / operator new) for
// memory is slow and its time varies. The first version used std::list,
// which allocates a new node for every order that rests and frees it when
// the order leaves. Now a slot is taken from a free list in the array and
// handed back when the order leaves: no allocation at all.
//
// Trades go into a buffer the caller owns and reuses (see add_limit), so
// matching does not allocate either.
//
// The id index used to be a std::unordered_map and each side a std::map.
// Both allocate a node per entry (per resting order, per new price level).
// IdIndex and PriceLadder keep everything in arrays sized up front, so once
// the arrays are warm the book makes no heap allocations at all.
// See BENCHMARKS.md for the before/after numbers of each step.
//
// One behaviour that comes from the ladder: a limit order priced more than
// PriceLadder::kMaxLevels ticks away from the prices already on its side
// is ignored (a "price band"), because the array can't stretch that far.
class OrderBook {
public:
    // The id index is a hash table. When it fills up it "rehashes": it
    // allocates a bigger table and moves every entry across, all inside one
    // unlucky add_limit call. With 85,000 resting orders that single call
    // took ~10 ms. Reserving room up front means it never has to grow
    // during trading. The order pool reserves the same number of slots.
    // See BENCHMARKS.md for the before/after numbers.
    explicit OrderBook(std::size_t expected_orders = 1'000'000)
        : locations_(expected_orders) {
        pool_.reserve(expected_orders);
    }

    // Matches the order against the opposite side, then rests whatever
    // quantity is left in the book. Appends the trades it produced, in
    // order, to `trades` (existing contents are kept, so clear it first).
    // Orders with zero quantity or an id already in the book are ignored.
    //
    // Why a caller-supplied buffer: returning a fresh std::vector<Trade>
    // allocates heap memory on every order that trades. The caller can
    // instead keep one vector, clear() it before each order and pass it in.
    // clear() keeps the memory, so after the first few orders this never
    // allocates again.
    void add_limit(const Order& order, std::vector<Trade>& trades);

    // Trades immediately against the best prices on the other side, at any
    // price, until filled or the other side runs out. A market order never
    // rests: any quantity left over is dropped. order.price is ignored.
    // Appends its trades to `trades`, like add_limit.
    void add_market(const Order& order, std::vector<Trade>& trades);

    // Convenience versions that return a new vector. Easier to use in tests,
    // tools and Python, but they allocate whenever there is a trade.
    std::vector<Trade> add_limit(const Order& order) {
        std::vector<Trade> trades;
        add_limit(order, trades);
        return trades;
    }
    std::vector<Trade> add_market(const Order& order) {
        std::vector<Trade> trades;
        add_market(order, trades);
        return trades;
    }

    // Removes a resting order. Returns false if the id is not in the book
    // (never added, already cancelled, or already fully filled).
    bool cancel(OrderId id);

    std::optional<Price> best_bid() const;
    std::optional<Price> best_ask() const;

    // Total resting quantity at one price on one side (0 if none).
    Quantity volume_at(Side side, Price price) const;

    // The best `levels` price levels on one side, best first, as
    // (price, total quantity) pairs. Used to draw the price ladder.
    std::vector<std::pair<Price, Quantity>> depth(Side side, std::size_t levels) const;

    // True if an order with this id is resting in the book.
    bool has_order(OrderId id) const { return locations_.contains(id); }

    // The resting order with this id (its remaining quantity), if any.
    std::optional<Order> find_order(OrderId id) const {
        Slot slot = locations_.find(id);
        if (slot == kNone) return std::nullopt;
        return pool_[slot].order;
    }

    // Number of orders currently resting in the book.
    std::size_t order_count() const { return locations_.size(); }

private:
    // Slots are named by their index in pool_. Indexes stay valid when the
    // array grows, pointers would not.
    using Slot = IdIndex::Slot;
    static constexpr Slot kNone = IdIndex::kNone;

    // One resting order plus its links to the orders before and after it
    // at the same price. A free slot uses `next` to link the free list.
    struct Node {
        Order order;
        Slot prev;
        Slot next;
    };

    using Level = PriceLadder::Level;

    Slot take_slot(const Order& order);       // from the free list, or a new slot
    void push_back(Level& level, Slot slot);  // newest order at this price
    void unlink(Level& level, Slot slot);     // remove from anywhere in the level
    void free_slot(Slot slot);                // give it back to the free list
    Quantity level_total(const Level& level) const;

    template <typename Crosses>
    void match(Order& incoming, PriceLadder& opposite, Crosses crosses,
               std::vector<Trade>& trades);

    void rest(const Order& order, PriceLadder& same);

    std::vector<Node> pool_;
    Slot free_head_ = kNone;  // first free slot, or kNone if all are in use

    PriceLadder bids_{true};   // highest price is best
    PriceLadder asks_{false};  // lowest price is best
    IdIndex locations_;
};

}  // namespace exchange
