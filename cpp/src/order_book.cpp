#include "exchange/order_book.hpp"

#include <algorithm>

namespace exchange {

void OrderBook::add_limit(const Order& order, std::vector<Trade>& trades) {
    if (order.quantity == 0 || locations_.contains(order.id)) {
        return;
    }
    // Make sure the order's side can hold its price before anything trades,
    // so an order outside the price band is ignored as a whole.
    PriceLadder& same = order.side == Side::Buy ? bids_ : asks_;
    if (same.make_room(order.price) == nullptr) {
        return;
    }

    Order incoming = order;
    if (incoming.side == Side::Buy) {
        // A buy crosses any ask priced at or below its limit.
        match(incoming, asks_, [&](Price ask) { return ask <= incoming.price; }, trades);
    } else {
        // A sell crosses any bid priced at or above its limit.
        match(incoming, bids_, [&](Price bid) { return bid >= incoming.price; }, trades);
    }
    rest(incoming, same);
}

void OrderBook::add_market(const Order& order, std::vector<Trade>& trades) {
    if (order.quantity == 0 || locations_.contains(order.id)) {
        return;
    }

    Order incoming = order;
    auto any_price = [](Price) { return true; };
    match(incoming, incoming.side == Side::Buy ? asks_ : bids_, any_price, trades);
    // no rest(): leftover quantity is dropped
}

template <typename Crosses>
void OrderBook::match(Order& incoming, PriceLadder& opposite, Crosses crosses,
                      std::vector<Trade>& trades) {
    while (incoming.quantity > 0 && !opposite.empty()) {
        const Price best = opposite.best();
        if (!crosses(best)) {
            break;  // the best opposite price is too far away; nothing more trades
        }

        Level& level = *opposite.find(best);
        Slot oldest = level.head;  // oldest order at this price
        Order& resting = pool_[oldest].order;
        Quantity filled = std::min(incoming.quantity, resting.quantity);

        trades.push_back(Trade{resting.id, incoming.id, resting.price, filled});
        incoming.quantity -= filled;
        resting.quantity -= filled;
        level.total -= filled;

        if (resting.quantity == 0) {
            locations_.erase(resting.id);
            unlink(level, oldest);
            free_slot(oldest);
            if (level.empty()) {
                opposite.on_emptied(best);
            }
        }
    }
}

// add_limit already called make_room for this price, so find() succeeds.
void OrderBook::rest(const Order& order, PriceLadder& same) {
    if (order.quantity == 0) {
        return;  // fully filled, nothing left to rest
    }
    Level& level = *same.find(order.price);
    const bool was_empty = level.empty();
    Slot slot = take_slot(order);
    push_back(level, slot);
    locations_.insert(order.id, slot);
    if (was_empty) {
        same.on_filled(order.price);
    }
}

bool OrderBook::cancel(OrderId id) {
    const Slot slot = locations_.find(id);
    if (slot == kNone) {
        return false;
    }
    const Order& order = pool_[slot].order;
    const Price price = order.price;
    PriceLadder& side = order.side == Side::Buy ? bids_ : asks_;

    Level& level = *side.find(price);
    unlink(level, slot);
    if (level.empty()) {
        side.on_emptied(price);
    }

    locations_.erase(id);
    free_slot(slot);
    return true;
}

// --- The order pool ----------------------------------------------------------
// A free slot's `next` points at the next free slot, so the free slots form a
// stack: free_slot pushes, take_slot pops. Only when no slot is free does the
// array grow by one, and room for that was reserved in the constructor.

OrderBook::Slot OrderBook::take_slot(const Order& order) {
    Slot slot;
    if (free_head_ != kNone) {
        slot = free_head_;
        free_head_ = pool_[slot].next;
    } else {
        slot = static_cast<Slot>(pool_.size());
        pool_.push_back(Node{});
    }
    pool_[slot] = Node{order, kNone, kNone};
    return slot;
}

void OrderBook::free_slot(Slot slot) {
    pool_[slot].next = free_head_;
    free_head_ = slot;
}

// Standard doubly linked list operations, with indexes instead of pointers.
void OrderBook::push_back(Level& level, Slot slot) {
    pool_[slot].prev = level.tail;
    pool_[slot].next = kNone;
    if (level.tail == kNone) {
        level.head = slot;
    } else {
        pool_[level.tail].next = slot;
    }
    level.tail = slot;
    level.total += pool_[slot].order.quantity;
}

void OrderBook::unlink(Level& level, Slot slot) {
    Node& node = pool_[slot];
    level.total -= node.order.quantity;  // 0 for an order that just filled
    if (node.prev == kNone) {
        level.head = node.next;
    } else {
        pool_[node.prev].next = node.next;
    }
    if (node.next == kNone) {
        level.tail = node.prev;
    } else {
        pool_[node.next].prev = node.prev;
    }
}

Quantity OrderBook::level_total(const Level& level) const { return level.total; }

std::optional<Price> OrderBook::best_bid() const {
    if (bids_.empty()) return std::nullopt;
    return bids_.best();
}

std::optional<Price> OrderBook::best_ask() const {
    if (asks_.empty()) return std::nullopt;
    return asks_.best();
}

Quantity OrderBook::volume_at(Side side, Price price) const {
    const Level* level = (side == Side::Buy ? bids_ : asks_).find(price);
    return level == nullptr ? 0 : level_total(*level);
}

std::vector<std::pair<Price, Quantity>> OrderBook::depth(Side side, std::size_t levels) const {
    std::vector<std::pair<Price, Quantity>> result;
    (side == Side::Buy ? bids_ : asks_).for_each_level(levels, [&](Price price, const Level& level) {
        result.emplace_back(price, level_total(level));
    });
    return result;
}

}  // namespace exchange
