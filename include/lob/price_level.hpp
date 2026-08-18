// price_level.hpp — the flat, tick-indexed price level array plus its
// bitset occupancy index. This is the data structure that makes FastBook
// fast: level lookup is `levels_[price - min_price]`, O(1) and
// prefetch-friendly, instead of a red-black tree descent.
//
// BAND SIZING: the array needs bounds because prices are conceptually
// unbounded. We take a fixed band [min_price, max_price] around a
// reference price, sized at construction from expected volatility (real
// venues have circuit-breaker limits, so a band is realistic, not a
// simplification). An order priced outside the band is rare — think
// "someone fat-fingered a limit order at 10x the market" — and falls
// back to a `std::map`, the same data structure NaiveBook uses for
// everything. That fallback is O(log n) instead of O(1), which is
// exactly the trade being made: correctness always, speed on the
// overwhelmingly common path.
#pragma once

#include "lob/types.hpp"
#include "lob/order.hpp"

#include <vector>
#include <map>
#include <bit>
#include <optional>
#include <cstdint>
#include <limits>
#include <algorithm>
#include <iterator>

namespace lob {

struct PriceLevel {
    Qty      total_qty   = 0;
    uint32_t order_count = 0;
    Order*   head = nullptr;   // FIFO front — highest priority
    Order*   tail = nullptr;   // FIFO back — where new/requeued orders join
};

// One side (bids or asks) of the fast book: a flat array over a fixed
// price band, plus a bitset recording which offsets currently hold a
// non-empty level. `ascending` controls scan direction — asks scan low
// price to high, bids scan high to low — so both "find the best level"
// and "find the next level while sweeping" reduce to a single
// std::countr_zero / std::countl_zero on one machine word in the common
// case, per SPEC.md §3's design table.
class LevelBand {
public:
    LevelBand(Price min_price, Price max_price)
        : min_price_(min_price),
          max_price_(max_price),
          band_size_(static_cast<size_t>(max_price - min_price) + 1) {
        levels_.resize(band_size_);
        words_.assign((band_size_ + 63) / 64, 0ULL);
    }

    bool in_band(Price px) const noexcept { return px >= min_price_ && px <= max_price_; }
    Price min_price() const noexcept { return min_price_; }
    Price max_price() const noexcept { return max_price_; }

    PriceLevel& level_at(Price px) noexcept { return levels_[idx(px)]; }
    const PriceLevel& level_at(Price px) const noexcept { return levels_[idx(px)]; }

    void mark_occupied(Price px) noexcept { set_bit(idx(px)); }
    void mark_empty(Price px) noexcept { clear_bit(idx(px)); }
    bool is_occupied(Price px) const noexcept { return test_bit(idx(px)); }

    // Best occupied level in scan direction (true = ascending/asks,
    // false = descending/bids). O(band_words) worst case, O(1) amortized
    // — the vast majority of books have the best price within the first
    // one or two 64-bit words of the touch. Considers the fallback map
    // too (see class header) so an out-of-band resting order is never
    // silently invisible to best-price queries.
    std::optional<Price> best(bool ascending) const {
        return ascending ? at_or_after(kMinPx) : at_or_before(kMaxPx);
    }

    // Next occupied level strictly beyond `px` in the scan direction —
    // used when a single aggressive order sweeps multiple levels.
    std::optional<Price> next(Price px, bool ascending) const {
        if (px == kMaxPx || px == kMinPx) return std::nullopt;  // avoid overflow at sentinels
        return ascending ? at_or_after(px + 1) : at_or_before(px - 1);
    }

    // Level acquisition / bookkeeping shared by both the flat-array fast
    // path and the fallback map, so book.hpp doesn't need to branch on
    // in_band() at every call site.
    PriceLevel& acquire_level(Price px) {
        return in_band(px) ? levels_[idx(px)] : fallback_[px];
    }
    // Const lookup for an ALREADY-occupied price (i.e. one just returned
    // by best()/next()) — never creates an entry. Used by read-only
    // callers (snapshot, full_state, the FOK liquidity walk) so they
    // don't need a const_cast to reach acquire_level().
    const PriceLevel& level_const(Price px) const {
        if (in_band(px)) return levels_[idx(px)];
        return fallback_.at(px);
    }
    void mark_nonempty(Price px) {
        if (in_band(px)) set_bit(idx(px));
        // fallback: keyed presence in the map already means "non-empty"
    }
    void reclaim_if_empty(Price px) {
        if (in_band(px)) {
            if (levels_[idx(px)].order_count == 0) clear_bit(idx(px));
        } else {
            auto it = fallback_.find(px);
            if (it != fallback_.end() && it->second.order_count == 0) fallback_.erase(it);
        }
    }

    // Slow-path fallback for prices outside the band. See file header.
    std::map<Price, PriceLevel>& fallback() noexcept { return fallback_; }
    const std::map<Price, PriceLevel>& fallback() const noexcept { return fallback_; }

private:
    static constexpr Price kMinPx = std::numeric_limits<Price>::min() + 1;
    static constexpr Price kMaxPx = std::numeric_limits<Price>::max() - 1;

    Price  min_price_, max_price_;
    size_t band_size_;
    std::vector<PriceLevel> levels_;
    std::vector<uint64_t>   words_;
    std::map<Price, PriceLevel> fallback_;  // rare path, deliberately the "obviously correct" structure

    size_t idx(Price px) const noexcept { return static_cast<size_t>(px - min_price_); }

    // First occupied price >= px across the flat array only.
    std::optional<Price> array_ge(Price px) const {
        if (px > max_price_) return std::nullopt;
        size_t start = (px <= min_price_) ? 0 : idx(px);
        auto r = scan_from(start, true);
        if (!r) return std::nullopt;
        return min_price_ + static_cast<Price>(*r);
    }
    // Last occupied price <= px across the flat array only.
    std::optional<Price> array_le(Price px) const {
        if (px < min_price_) return std::nullopt;
        size_t start = (px >= max_price_) ? band_size_ - 1 : idx(px);
        auto r = scan_from(start, false);
        if (!r) return std::nullopt;
        return min_price_ + static_cast<Price>(*r);
    }
    // Combine the flat array and the fallback map: first occupied price
    // >= px (ascending queries — asks) or <= px (descending — bids).
    std::optional<Price> at_or_after(Price px) const {
        auto a = array_ge(px);
        auto it = fallback_.lower_bound(px);
        std::optional<Price> f = (it != fallback_.end()) ? std::optional<Price>(it->first) : std::nullopt;
        if (a && f) return std::min(*a, *f);
        return a ? a : f;
    }
    std::optional<Price> at_or_before(Price px) const {
        auto a = array_le(px);
        auto it = fallback_.upper_bound(px);
        std::optional<Price> f = (it != fallback_.begin()) ? std::optional<Price>(std::prev(it)->first) : std::nullopt;
        if (a && f) return std::max(*a, *f);
        return a ? a : f;
    }

    void set_bit(size_t i) noexcept { words_[i / 64] |= (uint64_t{1} << (i % 64)); }
    void clear_bit(size_t i) noexcept { words_[i / 64] &= ~(uint64_t{1} << (i % 64)); }
    bool test_bit(size_t i) const noexcept { return (words_[i / 64] >> (i % 64)) & 1ULL; }

    // Nearest set bit at-or-after `start` (ascending) or at-or-before
    // `start` (descending). The masking of the boundary word is what
    // avoids a bit-by-bit scan for the overwhelmingly common case where
    // the answer is in the same word as `start`.
    std::optional<size_t> scan_from(size_t start, bool ascending) const {
        if (words_.empty()) return std::nullopt;
        if (ascending) {
            size_t w = start / 64;
            uint64_t mask = (start % 64 == 0) ? ~uint64_t{0} : (~uint64_t{0} << (start % 64));
            uint64_t cur = words_[w] & mask;
            if (cur != 0) {
                size_t i = w * 64 + static_cast<size_t>(std::countr_zero(cur));
                return (i < band_size_) ? std::optional<size_t>(i) : std::nullopt;
            }
            for (size_t ww = w + 1; ww < words_.size(); ++ww) {
                if (words_[ww] == 0) continue;
                size_t i = ww * 64 + static_cast<size_t>(std::countr_zero(words_[ww]));
                if (i < band_size_) return i;
            }
            return std::nullopt;
        } else {
            size_t w = start / 64;
            size_t bit_off = start % 64;
            uint64_t mask = (bit_off == 63) ? ~uint64_t{0} : ((uint64_t{1} << (bit_off + 1)) - 1);
            uint64_t cur = words_[w] & mask;
            if (cur != 0) {
                return w * 64 + static_cast<size_t>(63 - std::countl_zero(cur));
            }
            for (size_t ww = w; ww-- > 0;) {
                if (words_[ww] == 0) continue;
                return ww * 64 + static_cast<size_t>(63 - std::countl_zero(words_[ww]));
            }
            return std::nullopt;
        }
    }
};

}  // namespace lob
