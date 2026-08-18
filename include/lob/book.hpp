// book.hpp — FastBook: the allocation-free, cache-friendly matching engine.
//
// Same semantics as reference/naive_book.hpp — price-time priority, IOC/
// FOK/PostOnly/Iceberg, modify-priority rules, self-trade prevention —
// implemented over the fast data structures from SPEC.md §3:
//   - Pool<Order>       slab allocator, generation-checked handles
//   - OrderIdMap        open-addressing OrderId -> Handle
//   - LevelBand (x2)    flat tick-indexed array + bitset occupancy, per side
//   - intrusive FIFO    Order::prev/next, no separate list nodes
//
// This file is deliberately structured to mirror naive_book.hpp method for
// method, and to emit the SAME event sequence (same Trade/BookUpdate
// field values, including the hardcoded 0 timestamps NaiveBook uses) —
// that symmetry is what makes tests/property/test_differential.cpp a
// meaningful test instead of two implementations that happen to agree on
// final state while disagreeing on how they got there.
//
// EventSink is a template parameter, never virtual — see concepts.hpp.
#pragma once

#include "lob/types.hpp"
#include "lob/order.hpp"
#include "lob/concepts.hpp"
#include "lob/state_dump.hpp"
#include "lob/pool.hpp"
#include "lob/hashmap.hpp"
#include "lob/price_level.hpp"

#include <unordered_map>
#include <algorithm>
#include <optional>
#include <cassert>

namespace lob {

class FastBook {
public:
    // min_price/max_price define the fast-path band (inclusive, in ticks).
    // capacity is the pool size — the maximum number of simultaneously
    // resting orders. Both are config, not magic numbers: size the band
    // from expected volatility around a reference price, size capacity
    // from expected book depth with headroom.
    // Only CancelNewest is implemented (see naive_book.hpp's matching
    // note and types.hpp's StpPolicy comment). Passing anything else is
    // a loud failure, not a silently-ignored no-op — see the analogous
    // comment on NaiveBook's constructor.
    FastBook(Price min_price, Price max_price, size_t capacity,
             [[maybe_unused]] StpPolicy stp = StpPolicy::CancelNewest)
        : bids_(min_price, max_price),
          asks_(min_price, max_price),
          pool_(capacity),
          index_(capacity) {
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
        if (index_.find(no.id).has_value()) {
            sink.on_reject(Reject{no.id, RejectReason::InvalidQuantity, no.ts});
            return;
        }

        const Side side = no.side;
        const Side opp = opposite(side);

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
        if (taker_only) return;

        if (remaining > 0) {
            auto handle = pool_.acquire();
            if (!handle) {
                sink.on_reject(Reject{no.id, RejectReason::PoolExhausted, no.ts});
                return;
            }
            Qty visible = (no.display_qty > 0) ? std::min(no.display_qty, remaining) : remaining;
            Qty hidden  = remaining - visible;

            Order* o = pool_.get(*handle);
            *o = Order{};
            o->id = no.id;
            o->price = no.price;
            o->qty_remaining = visible;
            o->display_qty = no.display_qty;
            o->ts = next_seq_++;
            o->participant_id = no.participant_id;
            o->side = side;
            o->type = no.type;

            index_.insert(no.id, *handle);
            if (hidden > 0) iceberg_hidden_[no.id] = hidden;

            LevelBand& band = level_map(side);
            PriceLevel& lvl = band.acquire_level(no.price);
            list_push_back(lvl, o);
            band.mark_nonempty(no.price);

            sink.on_update(BookUpdate{BookUpdateKind::Add, no.id, side, no.price, visible, no.ts});
        }
    }

    template <EventSink Sink>
    void cancel(OrderId id, Sink& sink) {
        auto handle_opt = index_.find(id);
        if (!handle_opt) {
            sink.on_reject(Reject{id, RejectReason::UnknownOrderId, 0});
            return;
        }
        Order* o = pool_.get(*handle_opt);
        Side side = o->side;
        Price price = o->price;

        LevelBand& band = level_map(side);
        PriceLevel& lvl = band.acquire_level(price);
        list_remove(lvl, o);
        band.reclaim_if_empty(price);

        pool_.release(*handle_opt);
        index_.erase(id);
        iceberg_hidden_.erase(id);

        sink.on_update(BookUpdate{BookUpdateKind::Cancel, id, side, price, 0, 0});
    }

    template <EventSink Sink>
    void modify(OrderId id, Price new_price, Qty new_qty, Sink& sink) {
        auto handle_opt = index_.find(id);
        if (!handle_opt) {
            sink.on_reject(Reject{id, RejectReason::UnknownOrderId, 0});
            return;
        }
        if (new_qty <= 0) {
            sink.on_reject(Reject{id, RejectReason::InvalidQuantity, 0});
            return;
        }
        Order* o = pool_.get(*handle_opt);
        Side side = o->side;
        Price old_price = o->price;
        Qty hidden = iceberg_hidden_.contains(id) ? iceberg_hidden_[id] : 0;
        Qty total_before = o->qty_remaining + hidden;

        const bool price_changed = (new_price != old_price);
        const bool qty_increased = (new_qty > total_before);

        if (!price_changed && !qty_increased) {
            Qty delta = total_before - new_qty;
            Qty from_hidden = std::min(delta, hidden);
            if (from_hidden > 0) iceberg_hidden_[id] = hidden - from_hidden;
            delta -= from_hidden;

            LevelBand& band = level_map(side);
            PriceLevel& lvl = band.acquire_level(old_price);
            lvl.total_qty -= delta;
            o->qty_remaining -= delta;

            sink.on_update(BookUpdate{BookUpdateKind::ModifyQty, id, side, old_price, o->qty_remaining, 0});
            return;
        }

        Qty display = o->display_qty;
        OrderType type = o->type;
        uint32_t participant = o->participant_id;

        LevelBand& band = level_map(side);
        PriceLevel& lvl = band.acquire_level(old_price);
        list_remove(lvl, o);
        band.reclaim_if_empty(old_price);
        pool_.release(*handle_opt);
        index_.erase(id);
        iceberg_hidden_.erase(id);

        sink.on_update(BookUpdate{BookUpdateKind::Cancel, id, side, old_price, 0, 0});

        NewOrder replacement{id, new_price, new_qty, display, side, type, participant, 0};
        add(replacement, sink);
    }

    Price best_bid() const noexcept {
        auto r = bids_.best(false);
        return r ? *r : kInvalidPrice;
    }
    Price best_ask() const noexcept {
        auto r = asks_.best(true);
        return r ? *r : kInvalidPrice;
    }

    Qty depth_at(Side side, Price px) const noexcept {
        const LevelBand& band = level_map(side);
        if (band.in_band(px)) return band.level_at(px).total_qty;
        auto it = band.fallback().find(px);
        return (it != band.fallback().end()) ? it->second.total_qty : 0;
    }

    void snapshot(int levels, BookSnapshot& out) const noexcept {
        out.n_bids = 0;
        out.n_asks = 0;
        auto px = bids_.best(false);
        while (px && out.n_bids < levels && out.n_bids < BookSnapshot::kMaxLevels) {
            const PriceLevel& lvl = bids_.level_const(*px);
            out.bids[out.n_bids++] = {*px, lvl.total_qty, lvl.order_count};
            px = bids_.next(*px, false);
        }
        px = asks_.best(true);
        while (px && out.n_asks < levels && out.n_asks < BookSnapshot::kMaxLevels) {
            const PriceLevel& lvl = asks_.level_const(*px);
            out.asks[out.n_asks++] = {*px, lvl.total_qty, lvl.order_count};
            px = asks_.next(*px, true);
        }
    }

    StateDump full_state() const {
        StateDump dump;
        auto px = bids_.best(false);
        while (px) {
            const PriceLevel& lvl = bids_.level_const(*px);
            LevelView lv{*px, {}};
            for (Order* o = lvl.head; o != nullptr; o = o->next) {
                Qty h = iceberg_hidden_.contains(o->id) ? iceberg_hidden_.at(o->id) : 0;
                lv.orders.push_back({o->id, o->price, o->qty_remaining, o->display_qty, h, o->participant_id});
            }
            dump.bids.push_back(std::move(lv));
            px = bids_.next(*px, false);
        }
        px = asks_.best(true);
        while (px) {
            const PriceLevel& lvl = asks_.level_const(*px);
            LevelView lv{*px, {}};
            for (Order* o = lvl.head; o != nullptr; o = o->next) {
                Qty h = iceberg_hidden_.contains(o->id) ? iceberg_hidden_.at(o->id) : 0;
                lv.orders.push_back({o->id, o->price, o->qty_remaining, o->display_qty, h, o->participant_id});
            }
            dump.asks.push_back(std::move(lv));
            px = asks_.next(*px, true);
        }
        return dump;
    }

    size_t order_count() const noexcept { return index_.size(); }

    // Debug-build invariant sweep, per SPEC.md §5. Not called on the hot
    // path — this is O(book size), meant for assertion in tests and the
    // differential fuzzer, not production. Checks, in order:
    //  1. best_bid < best_ask (book never crosses)
    //  2. level.total_qty == sum of that level's order qty_remaining
    //  3. level.order_count matches the actual FIFO list length
    //  4. every order reachable from a level is also findable by ID, and
    //     the handle the index returns points back to that same order
    //  5. FIFO: ts is non-decreasing walking head -> tail
    //  6. pool accounting: live + free == capacity (should hold by
    //     construction; checked anyway as a canary for pool corruption)
    //  7. bitset occupancy matches which in-band levels are non-empty
    bool debug_invariants_ok() const {
        Price bb = best_bid(), ba = best_ask();
        if (bb != kInvalidPrice && ba != kInvalidPrice && !(bb < ba)) return false;

        for (const LevelBand* band : {&bids_, &asks_}) {
            for (auto px = band->best(band == &asks_); px; px = band->next(*px, band == &asks_)) {
                const PriceLevel& lvl = band->level_const(*px);
                Qty sum = 0;
                uint32_t count = 0;
                TimeNs last_ts = 0;
                for (Order* o = lvl.head; o != nullptr; o = o->next) {
                    sum += o->qty_remaining;
                    ++count;
                    if (o->ts < last_ts) return false;               // (5)
                    last_ts = o->ts;
                    auto h = index_.find(o->id);
                    if (!h) return false;                              // (4)
                    if (pool_.get(*h) != o) return false;               // (4)
                }
                if (sum != lvl.total_qty) return false;                // (2)
                if (count != lvl.order_count) return false;            // (3)
            }
            for (Price px = band->min_price(); px <= band->max_price(); ++px) {
                bool occ = band->is_occupied(px);
                bool nonempty = band->level_const(px).order_count > 0;
                if (occ != nonempty) return false;                     // (7)
            }
        }
        if (pool_.live_count() + pool_.free_count() != pool_.capacity()) return false;  // (6)
        return true;
    }

private:
    LevelBand bids_;
    LevelBand asks_;
    Pool<Order> pool_;
    OrderIdMap index_;
    std::unordered_map<OrderId, Qty> iceberg_hidden_;  // sparse: only iceberg orders pay for this
    uint64_t next_seq_ = 1;

    LevelBand& level_map(Side s) noexcept { return s == Side::Buy ? bids_ : asks_; }
    const LevelBand& level_map(Side s) const noexcept { return s == Side::Buy ? bids_ : asks_; }
    static bool ascending_for(Side s) noexcept { return s == Side::Sell; }  // asks ascend, bids descend

    static void list_push_back(PriceLevel& lvl, Order* o) {
        o->prev = lvl.tail;
        o->next = nullptr;
        if (lvl.tail) lvl.tail->next = o; else lvl.head = o;
        lvl.tail = o;
        lvl.total_qty += o->qty_remaining;
        ++lvl.order_count;
    }

    static void list_remove(PriceLevel& lvl, Order* o) {
        if (o->prev) o->prev->next = o->next; else lvl.head = o->next;
        if (o->next) o->next->prev = o->prev; else lvl.tail = o->prev;
        o->prev = o->next = nullptr;
        lvl.total_qty -= o->qty_remaining;
        --lvl.order_count;
    }

    static void apply_fill(PriceLevel& lvl, Order* o, Qty fill) {
        o->qty_remaining -= fill;
        lvl.total_qty -= fill;
    }

    static bool crosses(Side taker_side, Price taker_px, OrderType type, Price level_px) {
        if (type == OrderType::Market) return true;
        return taker_side == Side::Buy ? taker_px >= level_px : taker_px <= level_px;
    }

    bool crosses_any(Side opp, Side taker_side, Price taker_px) const {
        const LevelBand& band = level_map(opp);
        auto best = band.best(ascending_for(opp));
        if (!best) return false;
        return crosses(taker_side, taker_px, OrderType::Limit, *best);
    }

    // Non-mutating walk, mirrors NaiveBook::marketable_liquidity exactly
    // (including the same STP-stops-the-walk rule) for FOK pre-checks.
    Qty marketable_liquidity(Side opp, Side taker_side, Price taker_px, OrderType type,
                              uint32_t participant_id) const {
        Qty total = 0;
        const LevelBand& band = level_map(opp);
        bool asc = ascending_for(opp);
        auto px = band.best(asc);
        while (px) {
            if (!crosses(taker_side, taker_px, type, *px)) break;
            const PriceLevel& lvl = band.level_const(*px);
            for (Order* o = lvl.head; o != nullptr; o = o->next) {
                if (o->participant_id == participant_id) return total;
                total += o->qty_remaining;
            }
            px = band.next(*px, asc);
        }
        return total;
    }

    template <EventSink Sink>
    void match_against(Side opp, Side taker_side, Price taker_px, OrderType type, OrderId taker_id,
                        uint32_t taker_participant, Qty& remaining, Sink& sink, bool& stp_triggered) {
        LevelBand& band = level_map(opp);
        bool asc = ascending_for(opp);
        auto px_opt = band.best(asc);

        while (remaining > 0 && px_opt) {
            Price px = *px_opt;
            if (!crosses(taker_side, taker_px, type, px)) break;

            PriceLevel& lvl = band.acquire_level(px);
            Order* o = lvl.head;
            while (o != nullptr && remaining > 0) {
                if (o->participant_id == taker_participant) {
                    stp_triggered = true;
                    return;
                }
                Qty fill = std::min(remaining, o->qty_remaining);
                remaining -= fill;
                apply_fill(lvl, o, fill);

                sink.on_trade(Trade{taker_id, o->id, px, fill, taker_side, 0});
                sink.on_update(BookUpdate{BookUpdateKind::Fill, o->id, opp, px, o->qty_remaining, 0});
                sink.on_update(BookUpdate{BookUpdateKind::Fill, taker_id, taker_side, px, remaining, 0});

                Order* next_o = o->next;
                if (o->qty_remaining == 0) {
                    OrderId oid = o->id;
                    Handle oh = *index_.find(oid);
                    list_remove(lvl, o);

                    auto hid_it = iceberg_hidden_.find(oid);
                    if (o->display_qty > 0 && hid_it != iceberg_hidden_.end() && hid_it->second > 0) {
                        Qty refill = std::min(o->display_qty, hid_it->second);
                        hid_it->second -= refill;
                        o->qty_remaining = refill;
                        o->ts = next_seq_++;
                        sink.on_update(BookUpdate{BookUpdateKind::IcebergRefresh, oid, opp, px, o->qty_remaining, 0});
                        list_push_back(lvl, o);
                        band.mark_nonempty(px);
                    } else {
                        sink.on_update(BookUpdate{BookUpdateKind::Deplete, oid, opp, px, 0, 0});
                        index_.erase(oid);
                        iceberg_hidden_.erase(oid);
                        pool_.release(oh);
                        band.reclaim_if_empty(px);
                    }
                }
                o = next_o;
            }
            px_opt = band.best(asc);
        }
    }
};

}  // namespace lob
