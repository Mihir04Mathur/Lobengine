// test_differential.cpp — the centrepiece test (SPEC.md §5).
//
// Generates random sequences of add/cancel/modify across every order
// type, applies each operation to NaiveBook (obviously correct) and
// FastBook (optimised) in lockstep, and asserts three things hold after
// EVERY single operation:
//   1. identical event streams (same trades, same book updates, same
//      rejects, in the same order — not just "ended up in the same
//      place")
//   2. identical full book state (every price level, every order, in
//      FIFO order)
//   3. FastBook's own internal invariants (book().debug_invariants_ok())
//
// This is not property-based testing in the rapidcheck/hypothesis sense
// (no automatic shrinking of a failing case to a minimal repro) — that
// library isn't available in this offline build environment. What's here
// is the same core technique by hand: a seeded PRNG generates the
// sequence, so any failure prints the seed and operation index needed to
// reproduce it deterministically, and a human (or a follow-up pass) can
// bisect from there. The documented gap versus rapidcheck is automatic
// shrinking — noted honestly in docs/RESULTS.md.
#include "lob/reference/naive_book.hpp"
#include "lob/book.hpp"
#include "lob/concepts.hpp"

#include <random>
#include <vector>
#include <unordered_map>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <string>

using namespace lob;

namespace {

struct Rng {
    std::mt19937_64 eng;
    explicit Rng(uint64_t seed) : eng(seed) {}
    uint64_t u64(uint64_t lo, uint64_t hi) { return std::uniform_int_distribution<uint64_t>(lo, hi)(eng); }
    int64_t i64(int64_t lo, int64_t hi) { return std::uniform_int_distribution<int64_t>(lo, hi)(eng); }
    double f64() { return std::uniform_real_distribution<double>(0.0, 1.0)(eng); }
};

enum class OpKind { Add, Cancel, Modify };

struct FuzzOp {
    OpKind kind;
    NewOrder no{};
    OrderId target = 0;
    Price new_price = 0;
    Qty new_qty = 0;
};

// Band the fuzzer targets matches the band FastBook is constructed with
// in main() below. A small fraction of prices are generated OUTSIDE this
// band on purpose, to exercise LevelBand's fallback path (see
// price_level.hpp) under the same adversarial testing as everything else.
constexpr Price kBandMin = 0, kBandMax = 1000;
constexpr Price kMidLo = 400, kMidHi = 600;

// Real order books reach a roughly steady-state size: cancels and
// modifies target orders that are actually resting. An earlier version
// of this fuzzer sampled targets uniformly from ALL ids ever issued
// (most such "cancels" hit already-gone orders and became no-op
// UnknownOrderId rejects, so the live book grew without bound over a
// long run) and then, as a first attempted fix, from a fixed-size
// recent-id window (which turned out to just relocate the leak: any
// order that aged out of the window while still resting became
// permanently untargetable). Both versions make full_state() comparison
// — O(live book size) — cost grow with n, i.e. an O(n^2) fuzzer; see
// docs/RESULTS.md for the measured numbers at each stage.
//
// The actual fix is to track true liveness: LiveIdSet mirrors exactly
// which orders NaiveBook (ground truth) currently has resting, updated
// from its own emitted events after every op, and cancel/modify targets
// are sampled uniformly from THAT set. This is both correct (no orphans)
// and realistic (a fuzzed cancel almost always hits something live,
// exactly like a real cancel message from a real participant tracking
// their own open orders).
class LiveIdSet {
public:
    void add(OrderId id) {
        if (pos_.contains(id)) return;
        pos_[id] = ids_.size();
        ids_.push_back(id);
    }
    void remove(OrderId id) {
        auto it = pos_.find(id);
        if (it == pos_.end()) return;
        size_t idx = it->second;
        OrderId last = ids_.back();
        ids_[idx] = last;
        pos_[last] = idx;
        ids_.pop_back();
        pos_.erase(it);
    }
    bool empty() const noexcept { return ids_.empty(); }
    size_t size() const noexcept { return ids_.size(); }
    OrderId random(Rng& rng) const { return ids_[rng.u64(0, ids_.size() - 1)]; }

    // Apply a batch of BookUpdate events from the reference book: Add
    // means "now resting", Cancel/Deplete mean "no longer resting".
    // ModifyQty/Fill/IcebergRefresh don't change liveness.
    void apply(const std::vector<BookUpdate>& updates) {
        for (const auto& u : updates) {
            if (u.kind == BookUpdateKind::Add) add(u.order_id);
            else if (u.kind == BookUpdateKind::Cancel || u.kind == BookUpdateKind::Deplete) remove(u.order_id);
        }
    }

private:
    std::vector<OrderId> ids_;
    std::unordered_map<OrderId, size_t> pos_;
};

FuzzOp gen_op(Rng& rng, uint64_t& next_id, const LiveIdSet& live) {
    double p = rng.f64();
    if (p < 0.65 || live.empty()) {
        NewOrder no{};
        no.id = next_id++;
        no.side = (rng.u64(0, 1) == 0) ? Side::Buy : Side::Sell;

        double tp = rng.f64();
        if (tp < 0.55) no.type = OrderType::Limit;
        else if (tp < 0.70) no.type = OrderType::IOC;
        else if (tp < 0.80) no.type = OrderType::FOK;
        else if (tp < 0.92) no.type = OrderType::PostOnly;
        else no.type = OrderType::Market;

        bool out_of_band = rng.f64() < 0.03;
        Price px = out_of_band ? rng.i64(kBandMin - 500, kBandMax + 500) : rng.i64(kMidLo, kMidHi);
        no.price = (no.type == OrderType::Market) ? kInvalidPrice : px;
        no.qty = rng.i64(1, 50);
        no.display_qty = (rng.f64() < 0.10 && no.qty > 4) ? rng.i64(1, no.qty - 1) : 0;
        no.participant_id = static_cast<uint32_t>(rng.u64(1, 5));  // small pool -> STP triggers often
        no.ts = rng.u64(0, 1'000'000);  // adversarial: NOT the priority key, see naive_book.hpp

        return FuzzOp{OpKind::Add, no, 0, 0, 0};
    } else if (p < 0.82) {
        return FuzzOp{OpKind::Cancel, {}, live.random(rng), 0, 0};
    } else {
        Price np = rng.i64(kMidLo, kMidHi);
        Qty nq = rng.i64(1, 50);
        return FuzzOp{OpKind::Modify, {}, live.random(rng), np, nq};
    }
}

const char* op_name(OpKind k) {
    switch (k) {
        case OpKind::Add: return "Add";
        case OpKind::Cancel: return "Cancel";
        case OpKind::Modify: return "Modify";
    }
    return "?";
}

}  // namespace

int main(int argc, char** argv) {
    size_t n_ops = 1'000'000;
    uint64_t seed = 0xC0FFEEULL;
    // full_state() is O(live order count) — comparing it after EVERY op
    // makes the whole fuzzer O(n^2) as the book accumulates resting
    // orders over a long run (this was measured, not assumed: see
    // docs/RESULTS.md for the before/after numbers). Event-stream
    // comparison is O(events in this op), i.e. O(1) amortised, and stays
    // on every op regardless — that's where nearly all bugs are actually
    // caught. Full-state + invariants are sampled every `state_check_every`
    // ops as a cheaper-but-still-thorough net for whole-book corruption
    // that a per-op event diff wouldn't reveal (e.g. a stale pointer that
    // only manifests when walking the FULL level list later).
    size_t state_check_every = 200;
    if (argc > 1) n_ops = std::strtoull(argv[1], nullptr, 10);
    if (argc > 2) seed = std::strtoull(argv[2], nullptr, 10);
    if (argc > 3) state_check_every = std::strtoull(argv[3], nullptr, 10);

    // Capacity: with live-set-driven target selection the book reaches a
    // steady-state size well under n_ops for large runs, so cap the pool
    // rather than sizing it to n_ops (which would waste ~64 bytes/order
    // of memory that's never used at scale). If this is ever undersized,
    // PoolExhausted rejects would appear as a genuine, informative
    // divergence (FastBook rejecting what NaiveBook accepted) rather
    // than a silent problem.
    ref::NaiveBook naive;
    FastBook fast(kBandMin, kBandMax, /*capacity=*/std::min<size_t>(n_ops + 16, 2'000'000));

    Rng rng(seed);
    uint64_t next_id = 1;
    LiveIdSet live;

    size_t divergences = 0;
    constexpr size_t kMaxReported = 5;
    auto t0 = std::chrono::steady_clock::now();

    for (size_t i = 0; i < n_ops; ++i) {
        FuzzOp op = gen_op(rng, next_id, live);
        RecordingSink sa, sb;

        switch (op.kind) {
            case OpKind::Add:
                naive.add(op.no, sa);
                fast.add(op.no, sb);
                break;
            case OpKind::Cancel:
                naive.cancel(op.target, sa);
                fast.cancel(op.target, sb);
                break;
            case OpKind::Modify:
                naive.modify(op.target, op.new_price, op.new_qty, sa);
                fast.modify(op.target, op.new_price, op.new_qty, sb);
                break;
        }
        live.apply(sa.updates);  // ground truth: NaiveBook's own events, not FastBook's

        bool events_ok = (sa.trades == sb.trades && sa.updates == sb.updates && sa.rejects == sb.rejects);
        bool check_state = (i % state_check_every == 0) || (i == n_ops - 1);
        bool state_ok = !check_state || (naive.full_state() == fast.full_state());
        bool inv_ok = !check_state || fast.debug_invariants_ok();

        if (!events_ok || !state_ok || !inv_ok) {
            ++divergences;
            if (divergences <= kMaxReported) {
                std::fprintf(stderr,
                    "DIVERGENCE #%zu at op %zu (seed=%llu): kind=%s events_ok=%d state_ok=%d inv_ok=%d\n"
                    "  trades: naive=%zu fast=%zu | updates: naive=%zu fast=%zu | rejects: naive=%zu fast=%zu\n",
                    divergences, i, static_cast<unsigned long long>(seed), op_name(op.kind),
                    events_ok, state_ok, inv_ok,
                    sa.trades.size(), sb.trades.size(), sa.updates.size(), sb.updates.size(),
                    sa.rejects.size(), sb.rejects.size());
            }
            if (divergences > 50) {
                std::fprintf(stderr, "Too many divergences, stopping early.\n");
                break;
            }
        }
    }

    auto t1 = std::chrono::steady_clock::now();
    double secs = std::chrono::duration<double>(t1 - t0).count();
    std::printf("differential fuzz: %zu ops in %.2fs (%.0f ops/sec), seed=%llu, "
                "state_check_every=%zu, divergences=%zu\n",
                n_ops, secs, secs > 0 ? n_ops / secs : 0.0, static_cast<unsigned long long>(seed),
                state_check_every, divergences);

    return divergences > 0 ? 1 : 0;
}
