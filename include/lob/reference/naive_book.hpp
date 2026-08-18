// naive_book.hpp — the reference implementation. Correct, not fast.
//
// std::map<Price, std::list<NaiveOrder>> is the textbook data structure for
// a limit order book: a red-black tree keyed by price (giving sorted
// best-price access and O(log n) level lookup) with a doubly-linked list
// per level for FIFO time priority. It allocates on every insert, chases
// pointers on every traversal, and is slow — that's the point. Every line
// here optimises for "obviously matches the spec", never for speed. This
// is the oracle that FastBook (book.hpp) is differentially tested against
// in tests/property/test_differential.cpp.
//
// ORDERING KEY DESIGN NOTE: FIFO priority is NOT derived from the
// caller-supplied NewOrder::ts. In differential fuzzing the operation
// generator produces adversarial timestamps (duplicates, out-of-order,
// zero) — if priority depended on caller ts, NaiveBook and FastBook could
// legitimately disagree on tie-breaks without either being "wrong",
// which would make the test flaky rather than meaningful. Instead each
// book assigns its own internal monotonic sequence number on acceptance
// (add, or requeue on modify/iceberg-refresh). Because both books are fed
// the identical operation sequence in the identical order, their internal
// counters stay in lockstep and the comparison stays deterministic. This
// is a common gotcha in differential testing worth stating explicitly in
// an interview.
#pragma once

#include "lob/types.hpp"
#include "lob/order.hpp"
#include "lob/concepts.hpp"
#include "lob/state_dump.hpp"

#include <map>
#include <list>
#include <unordered_map>
#include <optional>
#include <algorithm>
#include <functional>
#include <utility>
#include <cassert>

namespace lob::ref {

struct NaiveOrder {
    OrderId   id;
    Price     price;
    Qty       qty_remaining;  // currently visible/workable remaining
    Qty       display_qty;    // iceberg clip size; 0 = not an iceberg
    Qty       hidden_qty;     // iceberg reserve not yet shown
    uint64_t  seq;            // engine-assigned monotonic priority key
    uint32_t  participant_id;
    Side      side;
    OrderType type;
};

class NaiveBook {
public:
    // Only CancelNewest is implemented (see the file-header design note
    // and types.hpp's StpPolicy comment for why). The parameter stays in
    // the constructor as a documented, checked extension point rather
    // than silently accepting-and-ignoring a policy the caller thinks
    // they're selecting — asking for a different policy is a loud
    // failure, not a quiet no-op.
    explicit NaiveBook([[maybe_unused]] StpPolicy stp = StpPolicy::CancelNewest) {
        assert(stp == StpPolicy::CancelNewest && "only StpPolicy::CancelNewest is implemented");
    }

    template <EventSink Sink>
    void add(const NewOrder& no, Sink& sink) {
        if (no.qty <= 0) {
            sink.on_reject(Reject{no.id, RejectReason::InvalidQuantity, no.ts});
            return;
        }
        if (no.type != OrderType::Market && no.price == kInvalidPrice) {
            sink.on_reject(Reject{no.id, RejectReason::InvalidQuantity, no.ts});
            return;
        }
        if (index_.contains(no.id)) {
            // Duplicate order id — reject rather than silently overwrite.
            sink.on_reject(Reject{no.id, RejectReason::InvalidQuantity, no.ts});
            return;
        }

        const Side side = no.side;
        const Side opp   = opposite(side);

        if (no.type == OrderType::FOK) {
            if (marketable_liquidity(opp, side, no.price, no.type, no.participant_id) < no.qty) {
                sink.on_reject(Reject{no.id, RejectReason::FokUnfillable, no.ts});
                return;
            }
        }
        if (no.type == OrderType::PostOnly && crosses_any(opp, side, no.price)) {
            sink.on_reject(Reject{no.id, RejectReason::WouldCross, no.ts});
            return;
        }

        Qty remaining = no.qty;
        bool stp_triggered = false;

        match_against(opp, side, no.price, no.type, no.id, no.participant_id, remaining, sink, stp_triggered);

        if (stp_triggered) {
            sink.on_reject(Reject{no.id, RejectReason::SelfTrade, no.ts});
            return;
        }

        const bool taker_only = (no.type == OrderType::IOC || no.type == OrderType::Market ||
                                  no.type == OrderType::FOK);
        if (taker_only) {
            return;  // any unfilled remainder is discarded, never rests
        }

        if (remaining > 0) {
            Qty visible = (no.display_qty > 0) ? std::min(no.display_qty, remaining) : remaining;
            Qty hidden  = remaining - visible;
            NaiveOrder ord{no.id, no.price, visible, no.display_qty, hidden,
                           next_seq_++, no.participant_id, side, no.type};
            insert(side, no.price, ord);
            sink.on_update(BookUpdate{BookUpdateKind::Add, no.id, side, no.price, visible, no.ts});
        }
    }

    template <EventSink Sink>
    void cancel(OrderId id, Sink& sink) {
        auto it = index_.find(id);
        if (it == index_.end()) {
            sink.on_reject(Reject{id, RejectReason::UnknownOrderId, 0});
            return;
        }
        auto [side, price] = it->second;
        remove_order(side, price, id);
        index_.erase(it);
        sink.on_update(BookUpdate{BookUpdateKind::Cancel, id, side, price, 0, 0});
    }

    template <EventSink Sink>
    void modify(OrderId id, Price new_price, Qty new_qty, Sink& sink) {
        auto it = index_.find(id);
        if (it == index_.end()) {
            sink.on_reject(Reject{id, RejectReason::UnknownOrderId, 0});
            return;
        }
        if (new_qty <= 0) {
            sink.on_reject(Reject{id, RejectReason::InvalidQuantity, 0});
            return;
        }
        auto [side, old_price] = it->second;
        auto& lvl = level_map(side);
        auto lit = lvl.find(old_price);
        auto oit = std::find_if(lit->second.begin(), lit->second.end(),
                                 [&](const NaiveOrder& o) { return o.id == id; });
        Qty total_before = oit->qty_remaining + oit->hidden_qty;

        // Rule: reducing quantity retains queue priority. Increasing quantity,
        // or changing price, loses priority (equivalent to cancel + new).
        const bool price_changed = (new_price != old_price);
        const bool qty_increased = (new_qty > total_before);

        if (!price_changed && !qty_increased) {
            // In-place reduction: shrink visible first, then hidden reserve.
            Qty delta = total_before - new_qty;  // amount removed, >= 0
            Qty from_hidden = std::min(delta, oit->hidden_qty);
            oit->hidden_qty -= from_hidden;
            delta -= from_hidden;
            oit->qty_remaining -= delta;
            sink.on_update(BookUpdate{BookUpdateKind::ModifyQty, id, side, old_price,
                                       oit->qty_remaining, 0});
            return;
        }

        // Loses priority: cancel then re-add at the back with a fresh seq.
        Qty display = oit->display_qty;
        uint32_t participant = oit->participant_id;
        OrderType type = oit->type;
        lit->second.erase(oit);
        if (lit->second.empty()) lvl.erase(lit);
        index_.erase(id);
        sink.on_update(BookUpdate{BookUpdateKind::Cancel, id, side, old_price, 0, 0});

        NewOrder replacement{id, new_price, new_qty, display, side, type, participant, 0};
        add(replacement, sink);
    }

    Price best_bid() const noexcept {
        return bids_.empty() ? kInvalidPrice : bids_.begin()->first;
    }
    Price best_ask() const noexcept {
        return asks_.empty() ? kInvalidPrice : asks_.begin()->first;
    }

    Qty depth_at(Side side, Price px) const noexcept {
        const auto& lvl = level_map(side);
        auto it = lvl.find(px);
        if (it == lvl.end()) return 0;
        Qty total = 0;
        for (const auto& o : it->second) total += o.qty_remaining;
        return total;
    }

    void snapshot(int levels, BookSnapshot& out) const noexcept {
        out.n_bids = 0;
        out.n_asks = 0;
        for (const auto& [px, lst] : bids_) {
            if (out.n_bids >= levels || out.n_bids >= BookSnapshot::kMaxLevels) break;
            Qty q = 0;
            for (const auto& o : lst) q += o.qty_remaining;
            out.bids[out.n_bids++] = {px, q, static_cast<uint32_t>(lst.size())};
        }
        for (const auto& [px, lst] : asks_) {
            if (out.n_asks >= levels || out.n_asks >= BookSnapshot::kMaxLevels) break;
            Qty q = 0;
            for (const auto& o : lst) q += o.qty_remaining;
            out.asks[out.n_asks++] = {px, q, static_cast<uint32_t>(lst.size())};
        }
    }

    StateDump full_state() const {
        StateDump dump;
        for (const auto& [px, lst] : bids_) {
            LevelView lv{px, {}};
            for (const auto& o : lst)
                lv.orders.push_back({o.id, o.price, o.qty_remaining, o.display_qty, o.hidden_qty, o.participant_id});
            dump.bids.push_back(std::move(lv));
        }
        for (const auto& [px, lst] : asks_) {
            LevelView lv{px, {}};
            for (const auto& o : lst)
                lv.orders.push_back({o.id, o.price, o.qty_remaining, o.display_qty, o.hidden_qty, o.participant_id});
            dump.asks.push_back(std::move(lv));
        }
        return dump;
    }

    size_t order_count() const noexcept { return index_.size(); }

private:
    // bids_ and asks_ must be the exact same C++ type for level_map() below
    // to return a single auto&-deduced reference regardless of side. A
    // std::map<Price,...,std::greater<Price>> and a plain
    // std::map<Price,...> are DIFFERENT types even though both are "just a
    // map of price to level" conceptually — the comparator is baked into
    // the type. Fix: one stateful comparator, direction chosen at
    // construction, so both sides share LevelMap.
    struct PriceCompare {
        bool ascending;  // asks: true (lowest first); bids: false (highest first)
        bool operator()(Price a, Price b) const noexcept {
            return ascending ? (a < b) : (a > b);
        }
    };
    using LevelMap = std::map<Price, std::list<NaiveOrder>, PriceCompare>;

    LevelMap bids_{PriceCompare{false}};  // best (highest) first
    LevelMap asks_{PriceCompare{true}};   // best (lowest) first
    std::unordered_map<OrderId, std::pair<Side, Price>> index_;
    uint64_t next_seq_ = 1;

    LevelMap& level_map(Side s) { return s == Side::Buy ? bids_ : asks_; }
    const LevelMap& level_map(Side s) const { return s == Side::Buy ? bids_ : asks_; }

    void insert(Side side, Price px, const NaiveOrder& o) {
        level_map(side)[px].push_back(o);
        index_[o.id] = {side, px};
    }

    void remove_order(Side side, Price px, OrderId id) {
        auto& lvl = level_map(side);
        auto it = lvl.find(px);
        auto& lst = it->second;
        lst.erase(std::find_if(lst.begin(), lst.end(), [&](const NaiveOrder& o) { return o.id == id; }));
        if (lst.empty()) lvl.erase(it);
    }

    static bool crosses(Side taker_side, Price taker_px, OrderType type, Price level_px) {
        if (type == OrderType::Market) return true;
        return taker_side == Side::Buy ? taker_px >= level_px : taker_px <= level_px;
    }

    bool crosses_any(Side opp, Side taker_side, Price taker_px) const {
        const auto& lvl = level_map(opp);
        if (lvl.empty()) return false;
        return crosses(taker_side, taker_px, OrderType::Limit, lvl.begin()->first);
    }

    // Non-mutating walk summing available opposite-side liquidity, honouring
    // the same self-trade stop rule the real match would hit. Used only for
    // the FOK pre-check pass — FOK must know before touching any state
    // whether it CAN fill in full, because a partial mutation followed by a
    // late-discovered shortfall would violate all-or-nothing semantics.
    Qty marketable_liquidity(Side opp, Side taker_side, Price taker_px, OrderType type,
                              uint32_t participant_id) const {
        Qty total = 0;
        const auto& lvl = level_map(opp);
        for (const auto& [px, lst] : lvl) {
            if (!crosses(taker_side, taker_px, type, px)) break;
            for (const auto& o : lst) {
                if (o.participant_id == participant_id) return total;  // STP would stop the walk here
                total += o.qty_remaining;
            }
        }
        return total;
    }

    template <EventSink Sink>
    void match_against(Side opp, Side taker_side, Price taker_px, OrderType type, OrderId taker_id,
                        uint32_t taker_participant, Qty& remaining, Sink& sink, bool& stp_triggered) {
        auto& lvl = level_map(opp);
        while (remaining > 0) {
            auto lit = lvl.begin();
            if (lit == lvl.end()) break;
            Price px = lit->first;
            if (!crosses(taker_side, taker_px, type, px)) break;

            auto& lst = lit->second;
            auto oit = lst.begin();
            while (oit != lst.end() && remaining > 0) {
                NaiveOrder& resting = *oit;
                if (resting.participant_id == taker_participant) {
                    stp_triggered = true;
                    return;
                }
                Qty fill = std::min(remaining, resting.qty_remaining);
                remaining -= fill;
                resting.qty_remaining -= fill;

                sink.on_trade(Trade{taker_id, resting.id, px, fill, taker_side, 0});
                sink.on_update(BookUpdate{BookUpdateKind::Fill, resting.id, opp, px, resting.qty_remaining, 0});
                sink.on_update(BookUpdate{BookUpdateKind::Fill, taker_id, taker_side, px, remaining, 0});

                if (resting.qty_remaining == 0) {
                    if (resting.display_qty > 0 && resting.hidden_qty > 0) {
                        Qty refill = std::min(resting.display_qty, resting.hidden_qty);
                        resting.hidden_qty -= refill;
                        resting.qty_remaining = refill;
                        resting.seq = next_seq_++;
                        sink.on_update(BookUpdate{BookUpdateKind::IcebergRefresh, resting.id, opp, px,
                                                   resting.qty_remaining, 0});
                        NaiveOrder moved = resting;
                        oit = lst.erase(oit);
                        lst.push_back(moved);  // refresh goes to the BACK of the queue — loses priority
                    } else {
                        sink.on_update(BookUpdate{BookUpdateKind::Deplete, resting.id, opp, px, 0, 0});
                        index_.erase(resting.id);
                        oit = lst.erase(oit);
                    }
                } else {
                    ++oit;
                }
            }
            if (lst.empty()) {
                lvl.erase(lit);
            }
        }
    }
};

}  // namespace lob::ref
