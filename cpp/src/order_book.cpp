#include "exchange/order_book.hpp"

#include <algorithm>

namespace exchange {

std::vector<Trade> OrderBook::add_limit(const Order& order) {
    std::vector<Trade> trades;
    if (order.quantity == 0 || locations_.contains(order.id)) {
        return trades;
    }

    Order incoming = order;
    if (incoming.side == Side::Buy) {
        // A buy crosses any ask priced at or below its limit.
        match(incoming, asks_, [&](Price ask) { return ask <= incoming.price; }, trades);
        rest(incoming, bids_);
    } else {
        // A sell crosses any bid priced at or above its limit.
        match(incoming, bids_, [&](Price bid) { return bid >= incoming.price; }, trades);
        rest(incoming, asks_);
    }
    return trades;
}

std::vector<Trade> OrderBook::add_market(const Order& order) {
    std::vector<Trade> trades;
    if (order.quantity == 0 || locations_.contains(order.id)) {
        return trades;
    }

    Order incoming = order;
    auto any_price = [](Price) { return true; };
    if (incoming.side == Side::Buy) {
        match(incoming, asks_, any_price, trades);
    } else {
        match(incoming, bids_, any_price, trades);
    }
    return trades;  // no rest(): leftover quantity is dropped
}

template <typename OppositeSide, typename Crosses>
void OrderBook::match(Order& incoming, OppositeSide& opposite, Crosses crosses,
                      std::vector<Trade>& trades) {
    while (incoming.quantity > 0 && !opposite.empty()) {
        auto best = opposite.begin();
        if (!crosses(best->first)) {
            break;  // the best opposite price is too far away; nothing more trades
        }

        Level& level = best->second;
        Slot oldest = level.head;  // oldest order at this price
        Order& resting = pool_[oldest].order;
        Quantity filled = std::min(incoming.quantity, resting.quantity);

        trades.push_back(Trade{resting.id, incoming.id, resting.price, filled});
        incoming.quantity -= filled;
        resting.quantity -= filled;

        if (resting.quantity == 0) {
            locations_.erase(resting.id);
            unlink(level, oldest);
            free_slot(oldest);
            if (level.head == kNone) {
                opposite.erase(best);
            }
        }
    }
}

template <typename SameSide>
void OrderBook::rest(const Order& order, SameSide& same) {
    if (order.quantity == 0) {
        return;  // fully filled, nothing left to rest
    }
    Slot slot = take_slot(order);
    push_back(same[order.price], slot);
    locations_[order.id] = slot;
}

bool OrderBook::cancel(OrderId id) {
    auto found = locations_.find(id);
    if (found == locations_.end()) {
        return false;
    }
    const Slot slot = found->second;
    const Order& order = pool_[slot].order;

    auto remove_from = [&](auto& side) {
        auto level = side.find(order.price);
        unlink(level->second, slot);
        if (level->second.head == kNone) {
            side.erase(level);
        }
    };
    if (order.side == Side::Buy) {
        remove_from(bids_);
    } else {
        remove_from(asks_);
    }

    locations_.erase(found);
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
}

void OrderBook::unlink(Level& level, Slot slot) {
    Node& node = pool_[slot];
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

Quantity OrderBook::level_total(const Level& level) const {
    Quantity total = 0;
    for (Slot s = level.head; s != kNone; s = pool_[s].next) {
        total += pool_[s].order.quantity;
    }
    return total;
}

std::optional<Price> OrderBook::best_bid() const {
    if (bids_.empty()) return std::nullopt;
    return bids_.begin()->first;
}

std::optional<Price> OrderBook::best_ask() const {
    if (asks_.empty()) return std::nullopt;
    return asks_.begin()->first;
}

Quantity OrderBook::volume_at(Side side, Price price) const {
    auto sum = [&](const auto& book_side) -> Quantity {
        auto level = book_side.find(price);
        if (level == book_side.end()) return 0;
        return level_total(level->second);
    };
    return side == Side::Buy ? sum(bids_) : sum(asks_);
}

std::vector<std::pair<Price, Quantity>> OrderBook::depth(Side side, std::size_t levels) const {
    std::vector<std::pair<Price, Quantity>> result;
    auto collect = [&](const auto& book_side) {
        for (const auto& [price, level] : book_side) {
            if (result.size() == levels) break;
            result.emplace_back(price, level_total(level));
        }
    };
    if (side == Side::Buy) {
        collect(bids_);
    } else {
        collect(asks_);
    }
    return result;
}

}  // namespace exchange
