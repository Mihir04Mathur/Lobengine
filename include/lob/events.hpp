// events.hpp — the output stream of a book operation.
//
// EventSink is a template/concept parameter everywhere it's used, NEVER a
// virtual base class. A virtual call on every fill in a sweep of a deep
// book is exactly the kind of indirection that shows up as the #1 frame
// in a flamegraph — vtable lookup defeats branch prediction and can't be
// inlined. Templating the sink lets the compiler inline the callback
// directly into the match loop. See book.hpp for the concept definition.
#pragma once

#include "lob/types.hpp"
#include <cstdint>

namespace lob {

struct Trade {
    OrderId aggressor_id;
    OrderId resting_id;
    Price   price;         // always the resting order's price (price improvement rule)
    Qty     qty;
    Side    aggressor_side;
    TimeNs  ts;

    friend bool operator==(const Trade&, const Trade&) = default;
};

enum class BookUpdateKind : uint8_t { Add, Cancel, ModifyQty, ModifyPriceQty, Fill, Deplete, IcebergRefresh };

struct BookUpdate {
    BookUpdateKind kind;
    OrderId        order_id;
    Side           side;
    Price          price;
    Qty            qty_remaining;   // post-event remaining quantity
    TimeNs         ts;

    friend bool operator==(const BookUpdate&, const BookUpdate&) = default;
};

struct Reject {
    OrderId      order_id;
    RejectReason reason;
    TimeNs       ts;

    friend bool operator==(const Reject&, const Reject&) = default;
};

// L2 snapshot output for research/replay export (see research/ofi.py).
struct L2Level {
    Price price;
    Qty   qty;
    uint32_t order_count;
};

struct BookSnapshot {
    TimeNs ts;
    static constexpr int kMaxLevels = 32;
    L2Level bids[kMaxLevels];
    L2Level asks[kMaxLevels];
    int     n_bids = 0;
    int     n_asks = 0;
};

}  // namespace lob
