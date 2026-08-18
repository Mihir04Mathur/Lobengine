// hashmap.hpp — open-addressing OrderId -> Handle map.
//
// Why not std::unordered_map? It's node-based: every insert is a heap
// allocation, and lookups chase a pointer to a separately-allocated node
// even after finding the right bucket. That's two cache misses where an
// open-addressing table gets one — the (key, value) pairs live directly
// in a flat array, so probing is a linear scan over contiguous memory,
// which is exactly what the CPU prefetcher is good at.
//
// DELETION WITHOUT DEGRADING: naive open addressing either can't delete
// (breaks probe chains for later entries) or uses tombstones forever
// (probe lengths grow unbounded on a long-running, cancel-heavy replay —
// and M6 replays 10M+ messages). This table uses tombstones but tracks
// how many, and triggers a compacting rehash once the tombstone ratio
// crosses a threshold. That rehash is O(capacity) and NOT allocation-free
// — it is explicitly a cold-path operation, expected to fire rarely
// relative to the hot insert/find/erase path, and its cost is amortized
// across many operations. A stricter (and harder to get right) design
// avoids tombstones entirely via backward-shift deletion; documented here
// as the improvement not taken, for the "what would you do differently"
// interview question.
#pragma once

#include "lob/types.hpp"
#include "lob/pool.hpp"

#include <vector>
#include <cstdint>
#include <optional>
#include <bit>

namespace lob {

class OrderIdMap {
public:
    explicit OrderIdMap(size_t expected_count) {
        size_t cap = 8;
        while (cap < expected_count * 2) cap <<= 1;  // keep load factor <= 0.5
        capacity_ = cap;
        mask_ = cap - 1;
        keys_.assign(cap, kEmptyKey);
        values_.assign(cap, Handle::invalid());
    }

    bool insert(OrderId id, Handle h) {
        if (occupied_ + tombstones_ >= capacity_ - capacity_ / 4) rehash(capacity_ * 2);
        size_t i = index_of(id);
        size_t first_tombstone = SIZE_MAX;
        while (keys_[i] != kEmptyKey) {
            if (keys_[i] == id) return false;  // duplicate id
            if (keys_[i] == kTombstoneKey && first_tombstone == SIZE_MAX) first_tombstone = i;
            i = (i + 1) & mask_;
        }
        size_t slot = (first_tombstone != SIZE_MAX) ? first_tombstone : i;
        if (first_tombstone != SIZE_MAX) --tombstones_;  // reused a tombstone slot
        keys_[slot] = id;
        values_[slot] = h;
        ++occupied_;
        return true;
    }

    std::optional<Handle> find(OrderId id) const {
        size_t i = index_of(id);
        while (keys_[i] != kEmptyKey) {
            if (keys_[i] == id) return values_[i];
            i = (i + 1) & mask_;
        }
        return std::nullopt;
    }

    bool erase(OrderId id) {
        size_t i = index_of(id);
        while (keys_[i] != kEmptyKey) {
            if (keys_[i] == id) {
                keys_[i] = kTombstoneKey;
                values_[i] = Handle::invalid();
                --occupied_;
                ++tombstones_;
                if (tombstones_ > capacity_ / 4) rehash(capacity_);  // compact, same size
                return true;
            }
            i = (i + 1) & mask_;
        }
        return false;
    }

    size_t size() const noexcept { return occupied_; }
    size_t capacity() const noexcept { return capacity_; }

private:
    static constexpr OrderId kEmptyKey = 0;              // kInvalidOrderId, reserved
    static constexpr OrderId kTombstoneKey = ~OrderId{0}; // all-ones, reserved

    size_t capacity_ = 0;
    size_t mask_ = 0;
    size_t occupied_ = 0;
    size_t tombstones_ = 0;
    std::vector<OrderId> keys_;
    std::vector<Handle> values_;

    size_t index_of(OrderId id) const {
        // splitmix64-style finalizer: OrderIds handed out sequentially by
        // callers would otherwise cluster in the low bits and defeat the
        // masking-to-power-of-two step; this spreads them uniformly.
        uint64_t x = id;
        x ^= x >> 33; x *= 0xff51afd7ed558ccdULL;
        x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ULL;
        x ^= x >> 33;
        return static_cast<size_t>(x) & mask_;
    }

    void rehash(size_t new_capacity) {
        std::vector<OrderId> old_keys = std::move(keys_);
        std::vector<Handle> old_values = std::move(values_);
        capacity_ = new_capacity;
        mask_ = capacity_ - 1;
        keys_.assign(capacity_, kEmptyKey);
        values_.assign(capacity_, Handle::invalid());
        occupied_ = 0;
        tombstones_ = 0;
        for (size_t i = 0; i < old_keys.size(); ++i) {
            if (old_keys[i] != kEmptyKey && old_keys[i] != kTombstoneKey) {
                insert(old_keys[i], old_values[i]);
            }
        }
    }
};

}  // namespace lob
