#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "exchange/id_index.hpp"
#include "exchange/types.hpp"

namespace exchange {

// A limit order book with price-time priority:
//   1. Better prices trade first (highest bid, lowest ask).
//   2. At the same price, the order that arrived first trades first.
//
// Built from standard containers plus one small hand-written piece:
//   - each side is a std::map from price to a "level" (a queue of orders),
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
// The id index used to be a std::unordered_map, which allocates a node per
// resting order. IdIndex keeps every entry in one pre-sized array instead
// (see id_index.hpp). The price maps still allocate a node per new price
// level. Giving them a std::pmr pool resource cut allocations but made the
// book slower, so they stay on the default allocator. See BENCHMARKS.md.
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

    // Oldest order at this price is head, newest is tail.
    struct Level {
        Slot head = kNone;
        Slot tail = kNone;
    };

    // Bids are sorted highest first and asks lowest first, so the best
    // price on either side is always begin().
    using Bids = std::map<Price, Level, std::greater<Price>>;
    using Asks = std::map<Price, Level, std::less<Price>>;

    Slot take_slot(const Order& order);       // from the free list, or a new slot
    void push_back(Level& level, Slot slot);  // newest order at this price
    void unlink(Level& level, Slot slot);     // remove from anywhere in the level
    void free_slot(Slot slot);                // give it back to the free list
    Quantity level_total(const Level& level) const;

    template <typename OppositeSide, typename Crosses>
    void match(Order& incoming, OppositeSide& opposite, Crosses crosses,
               std::vector<Trade>& trades);

    template <typename SameSide>
    void rest(const Order& order, SameSide& same);

    std::vector<Node> pool_;
    Slot free_head_ = kNone;  // first free slot, or kNone if all are in use

    Bids bids_;
    Asks asks_;
    IdIndex locations_;
};

}  // namespace exchange
