// pool.hpp — fixed-capacity slab allocator with generation-checked handles.
//
// The single allocation happens once, at Pool construction (sizing the
// backing vectors to `capacity`). After that, acquire()/release() are
// pure index arithmetic on pre-reserved vectors — no malloc, no free, no
// page fault from growth, ever, on the hot path. This is what "no `new`
// on the hot path" means in practice: it's not that we never call new; a
// pool has to come from somewhere. It's that we call it exactly once, at
// startup, for a size we've deliberately chosen to be enough.
//
// GENERATION COUNTERS — the use-after-free guard. A naive pool (just a
// free-list of indices) has a classic bug: hold a `Handle{index=5}`,
// someone cancels the order at slot 5 (returns it to the free list),
// a NEW order gets slot 5 recycled, and your stale handle now silently
// refers to a completely different order. This class of bug is exactly
// what generation counters catch: every slot has a generation number that
// increments on release(). A Handle carries the generation it was issued
// under. get() checks the handle's generation against the slot's CURRENT
// generation and returns nullptr on mismatch instead of a wrong pointer.
// This is the answer to "how do you avoid use-after-free with a pool
// allocator" in an interview.
#pragma once

#include <cstdint>
#include <vector>
#include <optional>
#include <cassert>

namespace lob {

struct Handle {
    uint32_t index;
    uint32_t generation;

    static constexpr Handle invalid() noexcept { return {UINT32_MAX, 0}; }
    friend bool operator==(const Handle&, const Handle&) = default;
};

template <typename T>
class Pool {
public:
    explicit Pool(size_t capacity)
        : capacity_(capacity), slots_(capacity), generations_(capacity, 0) {
        free_list_.reserve(capacity);
        for (size_t i = capacity; i-- > 0;) free_list_.push_back(static_cast<uint32_t>(i));
    }

    // Returns nullopt if the pool is exhausted. Callers on the hot path
    // (order add) are expected to size the pool generously up front and
    // treat exhaustion as an operational alert, not a normal-path branch —
    // see book.hpp's handling of PriceOutOfBand for the analogous pattern.
    std::optional<Handle> acquire() noexcept {
        if (free_list_.empty()) return std::nullopt;
        uint32_t idx = free_list_.back();
        free_list_.pop_back();
        return Handle{idx, generations_[idx]};
    }

    void release(Handle h) noexcept {
        assert(h.index < capacity_);
        assert(generations_[h.index] == h.generation && "double release or stale handle");
        ++generations_[h.index];   // invalidates every outstanding handle to this slot
        free_list_.push_back(h.index);
    }

    T* get(Handle h) noexcept {
        if (h.index >= capacity_ || generations_[h.index] != h.generation) return nullptr;
        return &slots_[h.index];
    }
    const T* get(Handle h) const noexcept {
        if (h.index >= capacity_ || generations_[h.index] != h.generation) return nullptr;
        return &slots_[h.index];
    }

    size_t capacity() const noexcept { return capacity_; }
    size_t live_count() const noexcept { return capacity_ - free_list_.size(); }
    size_t free_count() const noexcept { return free_list_.size(); }

private:
    size_t capacity_;
    std::vector<T> slots_;
    std::vector<uint32_t> generations_;
    std::vector<uint32_t> free_list_;
};

}  // namespace lob
