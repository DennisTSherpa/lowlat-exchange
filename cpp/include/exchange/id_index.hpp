#pragma once

#include <cstdint>
#include <vector>

#include "exchange/types.hpp"

namespace exchange {

// Maps an order id to its slot in the order pool. Used by the order book to
// find an order for cancel without searching.
//
// This replaces std::unordered_map<OrderId, Slot>. That hash table stores
// every entry in its own heap-allocated node, so each order that rested cost
// one allocation and each removal one free. IdIndex keeps all entries in one
// flat array instead ("open addressing"):
//
//   - The array size is a power of two, so "id mod size" is a cheap AND.
//   - An id's home position is id mod size. If that position is taken, try the
//     next one, and the next, until a free one turns up ("linear probing").
//     Lookups walk the same path and stop at the id or at a free entry.
//   - The array is kept at most half full, so these walks stay short.
//   - Removing an entry must not leave a gap in the middle of another id's
//     walk, or a later lookup would stop early and miss it. So after a
//     removal, the entries that follow are shifted back into the gap where
//     that is allowed ("backward-shift deletion"). No "deleted" markers.
//
// Like the order pool, the array is sized up front from the expected number
// of orders, so it does not grow during trading. If it does fill past half,
// it doubles and reinserts everything (correct, just one slow call).
class IdIndex {
public:
    using Slot = std::uint32_t;
    static constexpr Slot kNone = UINT32_MAX;  // "not found", and marks a free entry

    explicit IdIndex(std::size_t expected = 1024) {
        std::size_t capacity = 16;
        while (capacity < 2 * expected) {
            capacity *= 2;
        }
        entries_.assign(capacity, Entry{0, kNone});
        mask_ = capacity - 1;
    }

    // The slot stored for `id`, or kNone.
    Slot find(OrderId id) const {
        for (std::size_t i = home(id);; i = (i + 1) & mask_) {
            const Entry& e = entries_[i];
            if (e.slot == kNone) return kNone;
            if (e.id == id) return e.slot;
        }
    }

    bool contains(OrderId id) const { return find(id) != kNone; }

    // Adds id -> slot. The caller makes sure the id is not already present.
    void insert(OrderId id, Slot slot) {
        if (2 * (size_ + 1) > entries_.size()) {
            grow();
        }
        std::size_t i = home(id);
        while (entries_[i].slot != kNone) {
            i = (i + 1) & mask_;
        }
        entries_[i] = Entry{id, slot};
        ++size_;
    }

    // Removes id if present. Returns whether it was there.
    bool erase(OrderId id) {
        std::size_t gap = home(id);
        while (true) {
            if (entries_[gap].slot == kNone) return false;
            if (entries_[gap].id == id) break;
            gap = (gap + 1) & mask_;
        }
        entries_[gap].slot = kNone;
        --size_;

        // Walk the entries after the gap until a free one. An entry at j
        // whose home is h may move back into the gap only if the gap lies on
        // its walk from h to j, i.e. h is not strictly between gap and j.
        // Distances are measured going forward around the array.
        for (std::size_t j = (gap + 1) & mask_; entries_[j].slot != kNone; j = (j + 1) & mask_) {
            std::size_t h = home(entries_[j].id);
            if (((j - h) & mask_) >= ((j - gap) & mask_)) {
                entries_[gap] = entries_[j];
                entries_[j].slot = kNone;
                gap = j;
            }
        }
        return true;
    }

    std::size_t size() const { return size_; }
    std::size_t capacity() const { return entries_.size(); }

private:
    struct Entry {
        OrderId id;
        Slot slot;  // kNone means this entry is free
    };

    // The hash is just the low bits of the id. Ids mostly count up, so ids
    // that arrive close together land in neighbouring entries and share
    // cache lines. A scrambling hash (multiply by a big odd constant) was
    // tried first: it spread ids across the whole 32 MB array, nearly every
    // lookup missed the cache, and the book got slower. See BENCHMARKS.md.
    // Trade-off: ids picked to collide (multiples of the array size) would
    // make walks long. Here clients pick ids; a real venue would assign
    // ids itself, which removes that risk.
    std::size_t home(OrderId id) const {
        return static_cast<std::size_t>(id) & mask_;
    }

    void grow() {
        std::vector<Entry> old;
        old.swap(entries_);
        entries_.assign(old.size() * 2, Entry{0, kNone});
        mask_ = entries_.size() - 1;
        size_ = 0;
        for (const Entry& e : old) {
            if (e.slot != kNone) insert(e.id, e.slot);
        }
    }

    std::vector<Entry> entries_;
    std::size_t mask_ = 0;
    std::size_t size_ = 0;
};

}  // namespace exchange
