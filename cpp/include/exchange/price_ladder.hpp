#pragma once

#include <bit>
#include <cstdint>
#include <vector>

#include "exchange/id_index.hpp"
#include "exchange/types.hpp"

namespace exchange {

// One side of the book (all bids, or all asks), stored as a plain array with
// one entry per price tick: levels_[i] is the level at price base_ + i.
//
// This replaces std::map<Price, Level>. A map is a balanced tree: every new
// price level allocates a tree node, and finding a price walks down the tree
// (several cache misses). Prices are whole ticks and real orders cluster
// near the current price, so an array works better:
//
//   - Finding a price is one subtraction and one array index.
//   - The best price is remembered in best_. When the level at the best
//     price empties, we need the next non-empty level away from the market.
//     A bitmap answers that quickly: one bit per level, set while the level
//     holds orders. One 64-bit word covers 64 ticks, and one CPU instruction
//     (count leading/trailing zeros) finds the first set bit in a word, so
//     we skip empty prices 64 at a time instead of one at a time. This
//     matters when the book is sparse (big gaps between price levels).
//   - The array is allocated once. It covers a window of prices that is
//     centred on the first order's price. An order outside the window makes
//     the window bigger (double the size, extended towards that price). If
//     the side is empty, the window is just moved instead. Both are rare.
//   - A price more than kMaxLevels ticks from the window can't be held. The
//     book ignores such orders, like a real exchange's price band.
//
// The ladder only stores the head, tail and total quantity of each level's queue. The
// order book owns the queues (see order_book.hpp) and tells the ladder when
// a level becomes non-empty (on_filled) or empty (on_emptied).
class PriceLadder {
public:
    using Slot = IdIndex::Slot;
    static constexpr Slot kNone = IdIndex::kNone;

    // Oldest order at this price is head, newest is tail. `total` is the
    // quantity of all orders at this price, kept up to date by the order book
    // so reading it (for depth and the market-data feed) doesn't walk the queue.
    struct Level {
        Slot head = kNone;
        Slot tail = kNone;
        Quantity total = 0;
        bool empty() const { return head == kNone; }
    };

    // 4M levels of 12 bytes = 48 MB per side, at most.
    static constexpr std::int64_t kMaxLevels = std::int64_t{1} << 22;
    // Keeps base_ +/- kMaxLevels far away from integer overflow.
    static constexpr Price kMaxAbsPrice = std::int64_t{1} << 60;

    // higher_is_better: true for bids (highest price is best), false for asks.
    explicit PriceLadder(bool higher_is_better, std::size_t initial_levels = 4096)
        : higher_is_better_(higher_is_better),
          levels_(initial_levels < 2 ? 2 : initial_levels),
          bits_(word_count(levels_.size())) {}

    bool empty() const { return non_empty_levels_ == 0; }
    std::size_t level_count() const { return non_empty_levels_; }

    // The best price. Only valid when !empty().
    Price best() const { return best_; }

    // The level at `price`, or nullptr if the price is outside the window.
    Level* find(Price price) {
        if (price < base_ || price - base_ >= size()) return nullptr;
        return &levels_[price - base_];
    }
    const Level* find(Price price) const {
        return const_cast<PriceLadder*>(this)->find(price);
    }

    // Makes sure `price` is inside the window (moving or growing it if
    // needed) and returns its level, or nullptr if the price is too far away.
    Level* make_room(Price price) {
        if (price > kMaxAbsPrice || price < -kMaxAbsPrice) return nullptr;
        if (Level* level = find(price)) return level;

        if (empty()) {
            // Nothing rests on this side, so every level is empty: just move
            // the window so it is centred on the new price.
            base_ = price - size() / 2;
            return find(price);
        }

        // Grow. `needed` is the window size that would just reach the price.
        const std::int64_t needed = price < base_ ? size() + (base_ - price)
                                                  : price - base_ + 1;
        if (needed > kMaxLevels) return nullptr;
        std::int64_t new_size = 2 * size();
        if (new_size < needed) new_size = needed;
        if (new_size > kMaxLevels) new_size = kMaxLevels;

        // Extend towards the new price: below for a lower price, above for a
        // higher one. Copy the existing levels to their new position.
        const Price new_base = price < base_ ? base_ - (new_size - size()) : base_;
        std::vector<Level> grown(static_cast<std::size_t>(new_size));
        for (std::int64_t i = 0; i < size(); ++i) {
            grown[base_ - new_base + i] = levels_[i];
        }
        levels_.swap(grown);
        base_ = new_base;
        // Rebuild the bitmap for the new window (rare, like the copy above).
        bits_.assign(word_count(levels_.size()), 0);
        for (std::int64_t i = 0; i < size(); ++i) {
            if (!levels_[i].empty()) set_bit(i);
        }
        return find(price);
    }

    // The order book calls this after the level at `price` went from empty
    // to holding an order.
    void on_filled(Price price) {
        set_bit(price - base_);
        ++non_empty_levels_;
        if (non_empty_levels_ == 1 || better(price, best_)) {
            best_ = price;
        }
    }

    // The order book calls this after the level at `price` lost its last
    // order. If it was the best level, find the next non-empty level away
    // from the market. One exists, since the count is not zero, and it is
    // worse than the old best, so the search can't run off the array.
    void on_emptied(Price price) {
        clear_bit(price - base_);
        --non_empty_levels_;
        if (non_empty_levels_ == 0 || price != best_) return;
        best_ = base_ + next_worse(best_ - base_);
    }

    // Calls f(price, level) for up to `max_levels` non-empty levels, best
    // first. Stops early once every non-empty level has been visited.
    template <typename F>
    void for_each_level(std::size_t max_levels, F f) const {
        if (empty() || max_levels == 0) return;
        std::int64_t i = best_ - base_;
        for (std::size_t seen = 1;; ++seen) {
            f(base_ + i, levels_[i]);
            if (seen == max_levels || seen == non_empty_levels_) return;
            i = next_worse(i);
        }
    }

private:
    std::int64_t size() const { return static_cast<std::int64_t>(levels_.size()); }
    bool better(Price a, Price b) const { return higher_is_better_ ? a > b : a < b; }

    static std::size_t word_count(std::size_t levels) { return (levels + 63) / 64; }
    void set_bit(std::int64_t i) { bits_[i / 64] |= std::uint64_t{1} << (i % 64); }
    void clear_bit(std::int64_t i) { bits_[i / 64] &= ~(std::uint64_t{1} << (i % 64)); }

    // Index of the nearest non-empty level after i, going away from the
    // market (down for bids, up for asks). The caller makes sure one exists.
    std::int64_t next_worse(std::int64_t i) const {
        return higher_is_better_ ? next_below(i) : next_above(i);
    }

    // Nearest set bit above i. Mask off bits at or below i in i's word,
    // then move up word by word until one has a bit set. The lowest set
    // bit of that word is the answer (std::countr_zero counts the zero
    // bits below it).
    std::int64_t next_above(std::int64_t i) const {
        std::size_t w = static_cast<std::size_t>(i / 64);
        const int bit = static_cast<int>(i % 64);
        std::uint64_t word = bit == 63 ? 0 : bits_[w] & (~std::uint64_t{0} << (bit + 1));
        while (word == 0) word = bits_[++w];
        return static_cast<std::int64_t>(w * 64) + std::countr_zero(word);
    }

    // Nearest set bit below i: the mirror image, using the highest set bit.
    std::int64_t next_below(std::int64_t i) const {
        std::size_t w = static_cast<std::size_t>(i / 64);
        const int bit = static_cast<int>(i % 64);
        std::uint64_t word = bit == 0 ? 0 : bits_[w] & (~std::uint64_t{0} >> (64 - bit));
        while (word == 0) word = bits_[--w];
        return static_cast<std::int64_t>(w * 64) + 63 - std::countl_zero(word);
    }

    bool higher_is_better_;
    std::vector<Level> levels_;
    std::vector<std::uint64_t> bits_;  // bit i set <=> levels_[i] is not empty
    Price base_ = 0;  // price of levels_[0]
    Price best_ = 0;
    std::size_t non_empty_levels_ = 0;
};

}  // namespace exchange
