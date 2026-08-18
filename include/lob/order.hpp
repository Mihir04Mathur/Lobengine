// order.hpp — the Order POD and the messages used to create one.
//
// `Order` is deliberately sized to fit one cache line (64 bytes on x86-64)
// via alignas(64). Every field access during a match-loop sweep touches
// this struct, so keeping it to a single line means one cache-line fetch
// per order instead of two, and no false sharing between adjacent orders
// that live in the same pool slab. See docs/RESULTS.md for the `perf
// stat` cache-miss comparison with and without alignas.
//
// Two things are deliberately kept OUT of this struct to protect the
// 64-byte budget, both on the "cold path, rare case" principle:
//
//   1. Pool generation counters (use-after-free protection for recycled
//      slots) live in the pool's slot metadata (pool.hpp), not in Order.
//      The generation belongs to the HANDLE, not the payload.
//   2. Iceberg hidden reserve quantity lives in a small sparse side-table
//      in OrderBook (only populated for the minority of orders that are
//      icebergs), not as a field every non-iceberg order pays for. This
//      is "structure splitting": hot common-case data stays dense, cold
//      rare-case data lives elsewhere.
#pragma once

#include "lob/types.hpp"

namespace lob {

// What the caller submits. Distinct from Order (below) because a NewOrder
// carries no engine-internal state (no prev/next pointers — the engine
// assigns those on acceptance).
struct NewOrder {
    OrderId   id;              // caller-assigned, must be unique
    Price     price;           // ignored for Market orders
    Qty       qty;
    Qty       display_qty = 0; // iceberg clip size; 0 means "not an iceberg"
    Side      side;
    OrderType type = OrderType::Limit;
    uint32_t  participant_id = 0;
    TimeNs    ts = 0;          // caller-supplied monotonic arrival time
};

// The resting/working order as the engine sees it.
//
// prev/next form an intrusive doubly-linked list: the list pointers live
// INSIDE the Order object rather than in a separate std::list node. This
// is what makes cancel O(1) given a pointer, and insert/remove branch-free
// pointer surgery instead of a heap allocation. The tradeoff is that an
// Order can only ever be a member of one list at a time — fine here,
// because an order lives at exactly one (side, price) queue for its whole
// life.
//
// display_qty semantics (iceberg): 0 means this is a plain order and
// qty_remaining is the true remaining quantity. Non-zero means this is
// the CLIP SIZE the order should show; qty_remaining is the CURRENTLY
// VISIBLE remaining slice. When qty_remaining hits 0 and the side-table
// still has hidden reserve, OrderBook::refresh_iceberg refills
// qty_remaining up to display_qty and moves the order to the back of its
// level's queue (loses priority — this is the rule interviewers check).
struct alignas(64) Order {
    OrderId   id            = kInvalidOrderId;
    Price     price         = kInvalidPrice;
    Qty       qty_remaining = 0;
    Qty       display_qty   = 0;
    TimeNs    ts            = 0;   // arrival time; FIFO ordering key within a level
    uint32_t  participant_id = 0;
    Side      side{};
    OrderType type{};

    Order*    prev = nullptr;      // intrusive FIFO — older order (towards head)
    Order*    next = nullptr;      // intrusive FIFO — newer order (towards tail)
};

static_assert(sizeof(Order) == 64, "Order must fit exactly one cache line");

}  // namespace lob
