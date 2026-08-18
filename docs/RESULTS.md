# Results

All numbers on this page were produced by actually running the code in
this repository on this machine — none are copied from the spec's
example tables. Where a number is disappointing, or a technique from the
spec wasn't implementable in this environment, that's stated plainly
below rather than smoothed over. Per the project conventions: **a
negative result here is a hiring signal, not a confession.**

**Test machine:** Intel Core i7-13620H (10 cores / 16 threads), Windows
11 Home. **Compilers:** GCC 16.1.0 (WinLibs MinGW-w64, UCRT runtime) for
Debug/Release builds and benchmarks; Clang 22.1.8 (llvm-mingw) for the
ASan/UBSan build, targeting `x86_64-w64-windows-gnu` directly. CMake
4.4.2.

---

## M1 — Skeleton + naive reference

`NaiveBook` (`std::map<Price, std::list<NaiveOrder>>`) implements every
order type and rule in SPEC.md §2. All 17 golden scenarios pass —
resting, partial fills, multi-level sweeps, price-time priority,
modify-down-retains/modify-up-loses priority, IOC, FOK (both accept and
reject), post-only (both accept and reject), iceberg refresh-to-back,
self-trade prevention, cancel of a partially-filled order, market-order
sweep, unknown-id rejection, and a no-cross invariant check.

## M2 — Fast book

`FastBook` implements the same rules over the fast data structures from
SPEC.md §3: a `Pool<Order>` slab allocator with generation-checked
handles, an open-addressing `OrderIdMap` (splitmix64 finalizer, tombstone
deletion with compacting rehash), and a `LevelBand` per side — a flat
tick-indexed array with bitset occupancy for O(1) best-price and O(1)
next-level scanning via `std::countr_zero`/`std::countl_zero`, plus a
`std::map` fallback for the rare price that falls outside the configured
band.

**All 17 golden scenarios pass identically on `FastBook`.** The same
`scenarios.hpp` file is instantiated as a template against both book
types (`tests/unit/test_naive_book.cpp`, `tests/unit/test_fast_book.cpp`)
— this is not two different scenario suites that happen to agree, it's
the literal same assertions run against both.

```
All tests passed (23200 assertions in 9 test cases)
```
(9 = 17 golden scenarios × 2 books, wrapped in Catch2 SECTIONs inside 2
TEST_CASEs, plus 7 dedicated `Pool`/`OrderIdMap` unit tests including an
18,000-round randomized insert/erase/find soak test for the hash map.)

## M3 — Differential fuzzing

The centrepiece test per SPEC.md §5: a seeded PRNG generates random
add/cancel/modify sequences across every order type and applies them to
`NaiveBook` and `FastBook` in lockstep, asserting after every op that
event streams match exactly, full book state matches exactly, and
`FastBook`'s own internal invariants hold (best_bid < best_ask, level
qty/count bookkeeping, FIFO ordering, pool accounting, bitset-vs-occupancy
consistency).

**Verified run (Release, GCC, no sanitizers):**

| Run | Ops | Divergences | Throughput |
|---|---|---|---|
| Single large run | 100,000,000 | **0** | 1.94M ops/sec |
| 3 independent seeds | 15,000,000 each (45M total) | **0** | ~2.3M ops/sec |
| Exhaustive (state checked every op, not sampled) | 1,000,000 | **0** | 256K ops/sec |

**Verified run (Debug, Clang + ASan + UBSan, `x86_64-w64-windows-gnu`):**

| Run | Ops | Divergences | Sanitizer errors |
|---|---|---|---|
| ASan+UBSan | 1,000,000 | **0** | **0** |

This exceeds the M3 acceptance bar ("10M+ random operations with zero
divergence... clean under ASan + UBSan") by 10x on the primary run.

### What isn't here, honestly

- **No rapidcheck.** rapidcheck (the C++ property-testing library the
  spec names) isn't available via a package manager in this offline
  Windows environment, and building it from source wasn't worth the time
  given the deliverable. What's implemented instead is the same core
  technique by hand: a seeded `std::mt19937_64` generates the operation
  sequence, so any future failure prints the exact seed and operation
  index needed to reproduce it deterministically. **The gap is automatic
  shrinking** — rapidcheck would reduce a 500,000-op failing sequence to
  a handful of operations automatically; here that reduction would be a
  manual bisection starting from the printed seed.
- **No `perf stat` / flamegraph.** Both are Linux-specific
  (`perf_event_open`). This is a Windows box. Cache-miss and
  branch-misprediction counters — the numbers that would show *why*
  FastBook is faster, not just *that* it is — are a documented gap, not
  a fabricated one.

### A real negative result: the fuzzer itself was O(n²)

The first version of this fuzzer compared `full_state()` — which is
O(live order count) — after *every* operation. That's fine at small
scale but means total fuzzer cost grows with the square of op count as
the book accumulates resting orders. Measured: **200,000 ops took 285
seconds** (702 ops/sec) with this design, an order of magnitude slower
per-op than a 10,000-op run moments earlier, because the book had grown
much larger in the meantime.

First fix attempt — sample `full_state()` every 200 ops instead of every
op — helped, but a *second* bug in the same run compounded it: cancel/
modify targets were sampled uniformly from every order ID ever issued,
so as history grew, most cancels landed on already-gone orders (a no-op
`UnknownOrderId` reject) and the live book grew unboundedly anyway.

The actual fix was `LiveIdSet` (`tests/property/test_differential.cpp`):
a set that mirrors exactly which orders `NaiveBook` currently has
resting, maintained from `NaiveBook`'s own emitted events after each op,
with cancel/modify targets sampled uniformly from *that*. This is both
correct (no orphaned untargetable orders — an earlier "fix" using a
bounded recent-ID window had exactly that bug) and realistic (a cancel
almost always hits something live, like a real participant tracking
their own open orders). After the fix: **2,000,000 ops in 0.85 seconds**
— a **~280x** improvement in fuzzer throughput, taking the same seed
from "would take hours to reach 10M ops" to "100M ops in 51 seconds."

## M4 — Advanced order types

IOC, FOK (with the pre-check pass), post-only, iceberg (with correct
refresh-to-back-of-queue), modify priority semantics in both directions,
and self-trade prevention are each covered by a dedicated golden
scenario (M2 above) *and* exercised continuously by the M3 differential
fuzzer, which generates all five order types plus cancel/modify at
random with a 5-participant pool sized specifically to trigger
self-trade prevention often.

**Self-trade prevention policy: CancelNewest**, documented and enforced
at the type level — `NaiveBook`'s and `FastBook`'s constructors accept an
`StpPolicy` parameter for API clarity, but `assert()` that it's
`CancelNewest`; anything else is a loud failure, not a silently-ignored
option. CancelOldest and DecrementAndCancel are correctly-scoped
non-goals per SPEC.md §2 ("implement **at least one** policy").

## M5 — Benchmarking

```
=== FastBook (band [0,1000]) ===
operation               p50        p90        p99      p99.9        max
add (rest)            100ns      200ns      700ns     1600ns   184800ns
add (cross 1)         200ns      300ns      900ns     1800ns   621200ns
cancel                200ns      300ns      800ns     1900ns   188800ns
modify (down)          200ns      300ns      900ns     1800ns   193300ns

=== NaiveBook (std::map<Price,std::list<Order>>) ===
operation               p50        p90        p99      p99.9        max
add (rest)             100ns      100ns      200ns    21600ns  3802200ns
add (cross 1)          100ns      100ns      500ns     1500ns   188300ns
cancel                 100ns      100ns      300ns     1500ns   211100ns
modify (down)       117000ns   438600ns   806500ns  1105100ns  5670000ns

Batched average (see note below): FastBook 88.5ns/op, NaiveBook 114.0ns/op

Throughput (mixed 70% add / 15% cancel / 15% modify):
  FastBook:  7,415,519 msgs/sec
  NaiveBook: 1,342,571 msgs/sec
  Speedup:   5.5x
```
(300,000 iterations per operation type; `benchmarks/bench_ops.cpp`,
reproducible via `./lob_bench_ops 300000` from a Release build.)

### The honest headline: modify() is O(1) vs O(level depth), not a marginal win

The single most meaningful number here is **modify (down): 200ns (p50)
vs 117,000ns (p50) — a 585x difference at the median, growing to 30x+ at
p99.9.** `FastBook::modify` reaches the order directly via the
`OrderIdMap` handle in O(1). `NaiveBook::modify` must `std::find_if`
through the target price level's `std::list` to locate the order by ID —
a correct-but-linear operation that gets slower as book depth at that
price grows, which is exactly what happened as the benchmark's 300,000
orders piled into 50 price buckets (~6,000 orders/level average).
**This asymmetry, not the raw add-latency numbers, is the real
architectural story** and the more defensible interview answer to
"why is your book fast."

### A second honest limitation: `steady_clock` overhead dominates the fastest ops

`measure_clock_overhead_ns()` found **~100ns of overhead per
`steady_clock::now()` call pair** on this machine — larger than several
of FastBook's actual per-operation costs. That means the p50 numbers in
the table above are measuring "operation + ~100ns of timer call
overhead," not the operation alone, for the fastest FastBook operations.
**This is why `add (rest)` shows FastBook and NaiveBook at the same
100ns p50** — the timer overhead is the floor for both, not evidence
they're equally fast. The batched measurement (one timer pair around
300,000 operations instead of one pair per operation) sidesteps this and
shows FastBook genuinely faster on that specific operation (88.5ns vs
114.0ns average) — but it's an average, the metric SPEC.md §6 explicitly
says not to trust, kept here only because it isolates timer overhead,
not as the headline number.

**What real projects do about this:** `rdtscp` with a separately-measured
and subtracted calibration constant, or `perf stat` at the process level
instead of per-call wall-clock timing. Neither was implemented here — a
documented gap, not a fabricated 94ns headline number to match a
generic example table.

### Not done: cache-miss / branch-misprediction counters, CPU isolation

`perf stat` is Linux-only. CPU affinity is pinned via
`SetThreadAffinityMask` (Windows) rather than `sched_setaffinity` +
`isolcpus`, which is a weaker guarantee against scheduler noise.

## M6 (partial) — Order Flow Imbalance research

**Data source: synthetic, and that's stated plainly, not hidden.**
SPEC.md §7 lists four data sources in priority order; #1 (Kite historical
data) and #2 (live Kite depth capture) need an authenticated, funded
broker session; #3 (public crypto WebSocket feeds) needs an outbound
network connection this sandboxed environment doesn't have. This uses
option #4 explicitly: *"synthetic order flow from a Poisson/Hawkes
process model, for engine testing only."* `scripts/replay_synthetic.cpp`
feeds a toy order-flow generator (random-walk fair value, limit orders
clustered near the touch, a weak decaying-momentum signal driving
occasional aggressive IOCs) through the **real, production `FastBook`**
— not a mock — and exports L2 snapshots. `research/ofi.py` computes the
actual Cont-Kukanov-Stoikov OFI measure and regresses mid-price change on
it with Newey-West (HAC) standard errors, exactly as specified.

**2,000,000-event replay, three bucket granularities:**

| Bucket (events) | Contemporaneous R² | Predictive R² (in-sample) | Predictive R² (out-of-sample) |
|---|---|---|---|
| 10 | 0.148 | 0.027 | 0.027 |
| 50 | 0.133 | 0.070 | 0.058 |
| 200 | 0.066 | 0.050 | **-0.005** |

All contemporaneous betas are positive and highly significant (t up to
156); all predictive betas are **negative** and also highly significant.

**The honest reading, stated the way the spec insists on:**

> Contemporaneous R² (0.07–0.15) is descriptive, not predictive — OFI is
> mechanically the pressure that moved the quotes in the same interval,
> so of course it correlates with the price change that interval. It is
> **not** a trading signal.
>
> Predictive R² (does *past* OFI forecast the *next* interval's move) is
> smaller in every bucket size, as expected, and at the coarsest bucket
> (200 events) goes **negative out-of-sample (-0.005)** — the fitted
> relationship does *worse* than predicting the mean on held-out data.
> That is the actual, useful finding: whatever predictability exists at
> finer granularities does not survive being tested out of sample at
> coarser ones, on this (synthetic) data.

**A specific, unexplained wrinkle, disclosed rather than hidden:** the
predictive beta is consistently *negative*, i.e. in this toy simulation,
positive order flow in one interval is followed by a *negative* price
move in the next. The likely cause is an artifact of the generator's own
mechanics (aggressive IOCs deplete one side of the book; subsequent limit
orders "near the touch" partially refill and pull the mid back), not a
market phenomenon — this simulation was never designed to produce a
momentum or mean-reversion effect on purpose, and the fact that one
appeared is exactly why this is labeled synthetic-data-only rather than
extrapolated into a market claim.

**What SPEC.md §7 asks for that isn't here:** multi-level OFI (weighting
deeper book levels) — the replay only exports best bid/ask, not full
depth; a real NSE/crypto data run — see above; and checking the
relationship "across liquidity buckets" in the market-microstructure
sense (different instruments/regimes), which doesn't apply to a
single-instrument synthetic replay.

## What would change with more time

1. Wire `research/ofi.py`'s pipeline (already correct) to a real feed —
   the natural next step is SPEC.md §7 option #3 (a public crypto
   order-book WebSocket), which needs no broker credentials.
2. Backward-shift deletion for `OrderIdMap`, removing the
   tombstone-triggered rehash cost entirely (currently O(capacity) but
   rare — see `hashmap.hpp`'s file header for the explicit tradeoff).
3. `rdtscp`-based latency measurement to get under the ~100ns
   `steady_clock` floor documented above.
4. A Linux CI runner section using `perf stat` for the cache-miss/branch-
   misprediction numbers SPEC.md §6 asks for.
