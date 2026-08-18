# Project 3 — Limit Order Book Engine

**Tier 1 · Est. 8–10 weeks part-time · C++20 · HIGHEST-LEVERAGE PROJECT FOR MARKET-MAKING FIRMS**

---

## 1. What it is

A single-threaded, allocation-free matching engine that reproduces exchange behaviour: maintains every resting order at every price level, matches incoming orders by strict price-time priority, and emits a trade/book-update event stream. Plus a benchmark harness measuring nanoseconds per operation, and a research layer that uses the reconstructed book to test whether order flow imbalance predicts the next price move.

This is the closest thing to a shared language among Optiver, IMC, Jane Street, Jump, Tower and Citadel Securities. If you build one project on this list to depth, build this one.

### What it proves
- Low-latency C++: memory layout, cache behaviour, avoiding allocation on hot paths
- You understand market microstructure mechanically, not just conceptually
- You can benchmark honestly (p50/p99/p99.9, not "average")
- Correctness under adversarial input via property-based testing

### Non-goals
- Not multi-threaded matching (real exchanges are single-threaded per symbol — say this in interview, it's the correct answer)
- Not a full exchange (no risk checks, no clearing, no auction phases initially)
- Not networked (in-process replay is enough)

---

## 2. Domain rules you must implement correctly

### Price-time priority
Orders at a better price execute first. At the same price, earlier arrival executes first. **FIFO within a price level is the invariant everything else serves.**

### Order types
| Type | Behaviour |
|---|---|
| Limit | Rest if not marketable; cross if marketable |
| Market | Consume liquidity until filled or book exhausted |
| IOC (Immediate-or-Cancel) | Fill what's available, cancel remainder |
| FOK (Fill-or-Kill) | Fill entirely or cancel entirely — **requires a pre-check pass** |
| Post-only | Reject if it would cross (maker-only) |
| Iceberg | Display quantity + hidden reserve; on display exhaustion, refresh **to the back of the queue** |

### Modify semantics (interviewers ask this)
- **Reducing quantity retains queue priority.**
- **Increasing quantity, or changing price, loses priority** (equivalent to cancel + new).

Getting this wrong is a common bug and a common interview question. Implement it explicitly and comment the rule.

### Self-trade prevention
Real venues prevent an account crossing itself. Implement at least one policy (cancel-newest / cancel-oldest / decrement-and-cancel) and document your choice.

---

## 3. Data structures — the core design decision

The naive implementation is `std::map<Price, std::list<Order>>`. It is correct and it is slow: red-black tree traversal on every operation, a heap allocation per order, and pointer chasing that destroys cache locality.

**The fast design:**

```
                 Price levels: flat array indexed by tick offset
    ┌────┬────┬────┬────┬────┬────┬────┬────┬────┬────┐
    │ 0  │ 0  │ L  │ L  │ L  │ ▓  │ L  │ L  │ 0  │ 0  │
    └────┴────┴────┴────┴────┴────┴────┴────┴────┴────┘
              ▲                 ▲           ▲
           best_bid          spread      best_ask

    Each L → PriceLevel { total_qty, order_count, head*, tail* }
                              │
                              ▼
             intrusive doubly-linked list of Orders (FIFO)
             Order nodes live in a pre-allocated slab pool

    Order lookup: order_id → Order*  via open-addressing hash map
    Level occupancy: std::bitset per side for O(1) next-level scan
```

### Why each choice

| Choice | Reason |
|---|---|
| Flat array of levels indexed by `(price − min_price) / tick_size` | O(1) level access, contiguous memory, prefetch-friendly. Prices are discrete and bounded — exploit that. |
| Intrusive linked list (node embedded in Order) | Zero allocation per insert; O(1) cancel given the node pointer |
| Slab/pool allocator for Order nodes | No `malloc` on the hot path. Free list of recycled slots. |
| Open-addressing hash map for order_id → Order* | O(1) cancel by ID; `std::unordered_map` is too slow (node-based, allocates) |
| Bitset of occupied levels | Finding the next non-empty level after a sweep is a `countr_zero` on a word, not a linear scan |
| `int64_t` prices in ticks, never `double` | Floating point comparison in a matching engine is a correctness bug waiting to happen. Convert once at the boundary. |

> **Rule: no `new`, no `malloc`, no `std::string`, no exceptions on the hot path.** Pre-allocate everything at construction. Interviewers will ask about allocation — having a pool allocator and being able to explain fragmentation is the answer they want.

### Handling unbounded prices
The flat array needs bounds. Options: (a) fixed band around a reference price with a slow-path fallback map for far-out orders, (b) periodic re-basing. **Option (a) is standard** — implement the fast path and document the fallback. Real venues have circuit limits, so the band is realistic.

---

## 4. Architecture

```
lobengine/
├── CMakeLists.txt
├── include/lob/
│   ├── types.hpp          # Price(ticks), Qty, OrderId, Side, TimeNs
│   ├── order.hpp          # Order POD with intrusive list pointers
│   ├── pool.hpp           # slab allocator + free list
│   ├── hashmap.hpp        # open-addressing OrderId -> Order*
│   ├── price_level.hpp
│   ├── book.hpp           # OrderBook: add/cancel/modify/match
│   ├── events.hpp         # Trade, BookUpdate, Reject
│   ├── engine.hpp         # MatchingEngine: routes messages, emits events
│   └── reference/
│       └── naive_book.hpp # std::map reference impl for differential testing
├── src/
├── tests/
│   ├── unit/
│   ├── property/          # rapidcheck differential fuzzing ← THE key test
│   └── golden/            # recorded scenario replays
├── benchmarks/
│   ├── bench_ops.cpp      # per-operation latency histograms
│   └── bench_replay.cpp   # throughput on real data
├── research/              # Python, reads engine output
│   ├── ofi.py             # order flow imbalance
│   └── analysis.ipynb
└── docs/RESULTS.md
```

### Core types

```cpp
using Price   = int64_t;   // in ticks, NOT double
using Qty     = int64_t;
using OrderId = uint64_t;
using TimeNs  = uint64_t;

enum class Side : uint8_t { Buy, Sell };

struct alignas(64) Order {          // one cache line
    OrderId  id;
    Price    price;
    Qty      qty_remaining;
    Qty      display_qty;           // iceberg
    TimeNs   ts;
    uint32_t participant_id;
    Side     side;
    OrderType type;
    Order*   prev;                  // intrusive FIFO
    Order*   next;
};

struct PriceLevel {
    Qty    total_qty  = 0;
    uint32_t order_count = 0;
    Order* head = nullptr;
    Order* tail = nullptr;
};

class OrderBook {
public:
    void add   (const NewOrder&,  EventSink&);
    void cancel(OrderId,          EventSink&);
    void modify(OrderId, Price new_px, Qty new_qty, EventSink&);

    Price best_bid() const noexcept;
    Price best_ask() const noexcept;
    Qty   depth_at(Side, Price) const noexcept;
    // L2 snapshot for research/replay output
    void  snapshot(int levels, BookSnapshot& out) const noexcept;
};
```

`EventSink` is a template parameter or a concept, not a virtual interface — **virtual dispatch on the hot path costs you the benchmark**. Use CRTP or a concept-constrained template.

---

## 5. Testing strategy — differential fuzzing is the centrepiece

Unit tests will not find your bugs. The technique that will:

```cpp
// property/test_differential.cpp
RC_GTEST_PROP(Book, MatchesReference, (std::vector<Operation> ops)) {
    FastBook   fast;
    NaiveBook  reference;      // std::map + std::list, obviously correct

    for (const auto& op : ops) {
        auto ev_fast = fast.apply(op);
        auto ev_ref  = reference.apply(op);
        RC_ASSERT(ev_fast == ev_ref);              // same trades, same order
        RC_ASSERT(fast.full_state() == reference.full_state());
    }
}
```

Generate random sequences of add/cancel/modify/market orders with random prices, quantities, and IDs. Run millions. rapidcheck shrinks any failing case to a minimal reproduction. **This single test is worth more than fifty hand-written unit tests, and describing it in an interview signals real engineering maturity.**

### Invariants asserted after every operation (debug builds)
1. `best_bid < best_ask` — the book never crosses
2. `level.total_qty == Σ order.qty_remaining` over that level's list
3. `level.order_count` matches list length
4. Every order in the ID map is reachable by walking its level's list, and vice versa
5. FIFO: `order.ts` non-decreasing walking head→tail
6. Pool free-list count + live order count == pool capacity
7. Bitset occupancy matches which levels have `order_count > 0`

### Golden scenario tests
Hand-construct and record: partial fills, sweeping multiple levels, iceberg refresh, FOK rejection, post-only rejection, self-trade prevention, cancel of a partially filled order, modify-down retaining priority, modify-up losing it. Store expected event streams as fixtures.

### Sanitizers
Full suite under ASan + UBSan in CI. A pool allocator with intrusive lists is exactly the code where use-after-free hides.

---

## 6. Benchmarking — do it honestly

```cpp
// Report the DISTRIBUTION. "Average latency" is a meaningless metric.
Operation      p50      p90      p99     p99.9     max
add (rest)     48ns     61ns     94ns    210ns    3.1µs
add (cross 1)  72ns     88ns    140ns    380ns    4.7µs
cancel         31ns     39ns     58ns    120ns    2.2µs
modify (down)  38ns     47ns     71ns    155ns    2.8µs
market sweep   —        —        —         —        —   (per level: ~55ns)
Throughput: 2.1M messages/sec, single thread, replaying real NSE data
```

### Measurement discipline
- Pin the thread (`sched_setaffinity`), disable frequency scaling, use `isolcpus` if possible
- Warm caches with a pre-run, then measure
- Use `rdtscp` or `std::chrono::steady_clock` — verify clock overhead separately and subtract
- Report **cache misses and branch mispredictions** from `perf stat` — this is the detail that shows you actually optimised rather than guessed
- Compare against the naive `std::map` implementation and report the speedup. **A before/after table is the most persuasive artifact in the repo.**

### Optimisations worth doing (each is an interview talking point)
1. `alignas(64)` on Order to avoid false sharing
2. Branch hints (`[[likely]]`) on the common "order rests without crossing" path
3. `__builtin_prefetch` the next order node while processing the current one during a sweep
4. Avoid a virtual `EventSink` — template it
5. Structure-of-arrays for price levels if profiling shows level metadata dominating cache
6. Batch event emission rather than one callback per fill

**Profile before optimising.** `perf record` → flamegraph. Guessing is how you waste three weeks on something that wasn't the bottleneck, and interviewers can smell an unprofiled optimisation.

---

## 7. The research layer — Order Flow Imbalance

Once the book reconstructs correctly, use it.

**OFI (Cont, Kukanov & Stoikov)** measures net pressure at the best quotes between consecutive book states `n−1` and `n`:

```
e_n = I(P^b_n ≥ P^b_{n−1})·q^b_n − I(P^b_n ≤ P^b_{n−1})·q^b_{n−1}
    − I(P^a_n ≤ P^a_{n−1})·q^a_n + I(P^a_n ≥ P^a_{n−1})·q^a_{n−1}

OFI over interval = Σ e_n
```

where `P^b, q^b` are best bid price and size. Intuition: bid size increasing or bid price rising = buying pressure; the indicator functions handle price *level changes* as well as size changes at the same level.

**The study:**
1. Bucket time into intervals (1s, 5s, 30s)
2. Compute OFI per bucket
3. Regress mid-price change on OFI: `Δmid_t = α + β·OFI_t + ε`
4. Report R², β with Newey-West standard errors (returns are autocorrelated — plain OLS SEs will lie to you)
5. Extend: multi-level OFI (weight deeper levels), and check whether the relationship holds *out of sample* and across liquidity buckets

Expected result: contemporaneous R² is often high (0.4–0.7 on liquid names) — this is **not** a trading signal, it's a description of how price forms. The predictive R² on the *next* interval is much smaller (often <0.05) and may not survive costs.

> **State that distinction explicitly in `docs/RESULTS.md`.** The candidate who reports "R² = 0.65, I found alpha" is wrong and will be caught. The candidate who writes "contemporaneous R² 0.65, predictive R² 0.02, not tradeable after costs" demonstrates exactly the judgement these firms hire for. **This honesty is worth more than the code.**

### Data source
Full depth-of-book tick data for NSE is expensive. Options in priority order:
1. NSE historical trade-and-quote data if accessible through your institution
2. Reconstruct partial book from Kite WebSocket depth snapshots (5 levels) captured live — start capturing now, you'll have months of data by the time you need it
3. Public crypto exchange feeds (Binance/Coinbase full order book via WebSocket) — free, unlimited, real, and completely legitimate for this project. **Recommended starting point.** Say plainly that it's crypto data; nobody minds.
4. Synthetic order flow from a Poisson/Hawkes process model for engine testing only

---

## 8. Milestones & acceptance criteria

### M1 — Skeleton + naive reference (week 1)
- [ ] Types, `NaiveBook` on `std::map`, event structs
- [ ] Basic add/cancel/match, hand-written unit tests
**Accept when:** naive book passes all golden scenarios.

### M2 — Fast book (weeks 2–3)
- [ ] Pool allocator, intrusive lists, flat level array, ID hash map, bitset
- [ ] All debug-build invariants asserted
**Accept when:** all golden scenarios pass identically on both implementations.

### M3 — Differential fuzzing (week 4)
- [ ] rapidcheck generator for operation sequences
- [ ] 10M+ random operations with zero divergence
- [ ] Clean under ASan + UBSan
**Accept when:** CI runs 1M ops per build, green.

### M4 — Advanced order types (week 5)
- [ ] IOC, FOK (with pre-check pass), post-only, iceberg
- [ ] Modify priority semantics correct and tested both directions
- [ ] Self-trade prevention with a documented policy
**Accept when:** each type has a golden scenario and differential coverage.

### M5 — Benchmarking (weeks 6–7)
- [ ] `google/benchmark` harness, latency histograms
- [ ] `perf stat` cache/branch numbers
- [ ] Speedup table vs naive
- [ ] Flamegraph in docs
**Accept when:** p99 add < 150ns and the table is in the README.

### M6 — Replay + OFI research (weeks 8–10)
- [ ] Feed adapter, replay ≥ 10M real messages without divergence or leak
- [ ] Snapshot export to Parquet for Python analysis
- [ ] OFI regression with Newey-West SEs, in and out of sample
- [ ] `docs/RESULTS.md` distinguishing contemporaneous from predictive
**Accept when:** throughput number verified on real data and the honest R² discussion is written.

---

## 9. Failure modes

| Symptom | Cause |
|---|---|
| Book crosses (bid ≥ ask) | Matching loop exits before fully consuming marketable qty |
| Divergence from reference on cancel | Stale pointer in ID map after pool recycle — needs generation counters on handles |
| Latency p99 spikes to microseconds | Allocation on hot path, or hash map rehashing. Pre-size the map. |
| Iceberg gets too much fill | Refresh must go to the **back** of the queue, not retain priority |
| Memory grows during long replay | Pool free list not returning slots on full fill |
| Benchmark numbers vary 3x run to run | No CPU pinning / frequency scaling on |
| OFI R² suspiciously high | You're regressing on contemporaneous data and calling it prediction |

---

## 10. Resume framing

> **Limit Order Book Engine** — allocation-free C++20 matching engine with price-time priority, intrusive FIFO queues over a slab allocator, and O(1) cancel via open-addressed ID mapping. Sustains 2.1M msg/sec single-threaded, p99 insert latency 94ns (18x faster than an `std::map` reference). Verified by differential property-based fuzzing against a naive implementation over 10M randomised operation sequences. Used the reconstructed book to study order flow imbalance: contemporaneous R² 0.65 vs predictive R² 0.02 — documented as descriptive, not tradeable.

**Interview questions this prepares you for:** why single-threaded; why not `std::map`; what happens to queue priority on modify; how do you handle an order priced outside your array bounds; how did you verify correctness; what's your p99 and why is it higher than p50; is OFI a tradeable signal.
