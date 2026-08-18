// types.hpp — primitive types shared across the engine.
//
// Design rule (see docs/RESULTS.md and README "Validation"): prices are
// ALWAYS integers, denominated in ticks, never double. Floating point
// equality/ordering in a matching engine is a correctness bug waiting to
// happen — 0.1 + 0.2 != 0.3, and a price level lookup that silently maps
// two "equal" prices to different array slots corrupts the book. Convert
// from decimal string/double at the system boundary (order entry parsing)
// exactly once, using round() with a documented tick_size, and never again.
#pragma once

#include <cstdint>
#include <limits>

namespace lob {

using Price   = int64_t;   // price in ticks, relative to instrument tick_size
using Qty     = int64_t;   // quantity in the instrument's base lot unit
using OrderId = uint64_t;  // caller-assigned, must be unique per book
using TimeNs  = uint64_t;  // monotonic nanoseconds, NOT wall clock (see engine.hpp)

inline constexpr Price kInvalidPrice = std::numeric_limits<Price>::min();
inline constexpr Qty   kInvalidQty   = 0;
inline constexpr OrderId kInvalidOrderId = 0;  // 0 is reserved, never assign it

enum class Side : uint8_t { Buy, Sell };

inline constexpr Side opposite(Side s) noexcept {
    return s == Side::Buy ? Side::Sell : Side::Buy;
}

enum class OrderType : uint8_t {
    Limit,       // rest if not marketable, cross if marketable
    Market,      // consume liquidity until filled or book exhausted
    IOC,         // immediate-or-cancel: fill what's available, cancel remainder
    FOK,         // fill-or-kill: fill entirely or cancel entirely (pre-check pass)
    PostOnly,    // reject if it would cross (maker-only)
};

// Self-trade prevention policy. We implement cancel-newest: when an
// incoming order would match against a resting order from the same
// participant, the incoming (newest) order is cancelled at that price
// level instead of matching. This is the simplest policy to reason about
// and to test, and it's one of the three policies real venues document
// (cancel-newest / cancel-oldest / decrement-and-cancel). Documented here
// because "which STP policy and why" is a standard interview question.
enum class StpPolicy : uint8_t { CancelNewest, CancelOldest, DecrementAndCancel };

enum class RejectReason : uint8_t {
    None,
    WouldCross,          // post-only order was marketable
    FokUnfillable,        // FOK could not be filled in full
    SelfTrade,            // self-trade prevention triggered
    PriceOutOfBand,        // price fell outside the fast-path level array
    UnknownOrderId,        // cancel/modify referenced a non-existent order
    InvalidQuantity,
    PoolExhausted,          // FastBook-only: fixed-capacity order pool is full
};

}  // namespace lob
