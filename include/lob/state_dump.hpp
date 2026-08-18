// state_dump.hpp — canonical, comparable snapshot of a book's full internal
// state. This is the backbone of differential testing: after every
// operation, the fuzzer calls full_state() on both NaiveBook and FastBook
// and asserts structural equality. If a fast-path optimisation (pool
// recycling, bitset occupancy, hash map probing) ever diverges from the
// obviously-correct reference, this catches it — a `RC_ASSERT(a == b)`
// on plain data is worth more than fifty targeted unit tests because it
// doesn't just test scenarios you thought of.
#pragma once

#include "lob/types.hpp"
#include <vector>

namespace lob {

struct OrderView {
    OrderId  id;
    Price    price;
    Qty      qty_remaining;   // currently displayed/visible remaining
    Qty      display_qty;     // iceberg clip size, 0 if not iceberg
    Qty      hidden_qty;      // iceberg reserve not yet shown
    uint32_t participant_id;

    friend bool operator==(const OrderView&, const OrderView&) = default;
};

struct LevelView {
    Price price;
    std::vector<OrderView> orders;  // FIFO: index 0 is head (highest priority)

    friend bool operator==(const LevelView&, const LevelView&) = default;
};

struct StateDump {
    std::vector<LevelView> bids;  // best (highest price) first
    std::vector<LevelView> asks;  // best (lowest price) first

    friend bool operator==(const StateDump&, const StateDump&) = default;
};

}  // namespace lob
