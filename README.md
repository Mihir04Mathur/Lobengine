# Limit Order Book Engine — allocation-free C++20 matching engine with price-time priority

**Headline result:** Differentially fuzz-tested against an independent reference
implementation over **100,000,000 randomized operations with zero
divergences** (Release build; a separate 1,000,000-op run is clean under
AddressSanitizer + UndefinedBehaviorSanitizer). `modify()` is **O(1)** via
a generation-checked pool handle vs the reference's **O(level depth)**
`std::list` scan — measured 200ns vs 117,000ns at the median on a
300,000-order book. All numbers in this README and in
[`docs/RESULTS.md`](docs/RESULTS.md) come from actually running the code
in this repo — see that file for the full picture, including what didn't
work.

## Why this exists

A single-threaded, allocation-free matching engine that reproduces
exchange behaviour: it maintains every resting order at every price
level, matches incoming orders by strict price-time priority, and emits
a trade/book-update event stream — the same mechanics real venues use,
not a simplified simulation of them. What's non-obvious about it: the
whole design exists to be **differentially tested** against a second,
deliberately naive implementation (`std::map` + `std::list`, obviously
correct, not fast), so that "is it fast" and "is it correct" are two
separate, separately-verified claims rather than one hopeful one. See
[`SPEC.md`](SPEC.md) for the full design brief this was built against.

## Quickstart

Requires CMake ≥ 3.20 and a C++20 compiler (tested with GCC 16.1 / MinGW-w64
and Clang 22.1 / llvm-mingw on Windows; any modern GCC/Clang on Linux/macOS
should work unmodified — this repo has no OS-specific code outside the
optional CPU-affinity call in the benchmark harness).

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./build/lob_tests                              # 23,200 assertions, golden scenarios on both books
./build/lob_differential_fuzz 1000000           # 1M-op differential fuzz, ~1s
./build/lob_bench_ops 100000                    # latency + throughput benchmark
```

To reproduce the OFI research layer:
```bash
./build/lob_replay_synthetic 2000000 1 research/snapshots.csv
python -m pip install numpy pandas statsmodels
python research/ofi.py research/snapshots.csv
```

## Architecture

```
lobengine/
├── include/lob/
│   ├── types.hpp, order.hpp, events.hpp, concepts.hpp   # core types; EventSink is a
│   │                                                      # template concept, never virtual
│   ├── pool.hpp             # slab allocator, generation-checked handles (UAF-safe recycling)
│   ├── hashmap.hpp          # open-addressing OrderId -> Handle (tombstone deletion)
│   ├── price_level.hpp      # flat tick-indexed array + bitset occupancy, per side
│   ├── book.hpp             # FastBook — the engine under test
│   └── reference/naive_book.hpp   # NaiveBook — std::map+std::list oracle
├── tests/
│   ├── golden/scenarios.hpp # 17 scenarios, templated over BOTH book types
│   ├── unit/                # + Pool/OrderIdMap-specific tests
│   └── property/test_differential.cpp   # the centrepiece: seeded fuzzer, event+state+invariant diff
├── benchmarks/bench_ops.cpp # p50/p90/p99/p99.9/max latency histograms, FastBook vs NaiveBook
├── scripts/replay_synthetic.cpp   # feeds synthetic flow through the REAL FastBook, exports L2 snapshots
├── research/ofi.py          # Cont-Kukanov-Stoikov OFI, Newey-West regression
└── docs/RESULTS.md          # the honest numbers, including three negative results
```

- **Price-time priority**, FIFO within a level, is the invariant
  everything else serves — see `naive_book.hpp`'s header for why the
  FIFO key is an internally-assigned sequence number, not the
  caller-supplied timestamp (a subtlety that matters specifically for
  differential fuzzing against adversarial input).
- **`Price`/`Qty` are `int64_t` in ticks, never `double`** — float
  comparison in a matching engine is a correctness bug waiting to
  happen.
- **No `new`/`malloc` on `FastBook`'s hot path.** The `Order` pool, the
  hashmap's backing arrays, and both `LevelBand`s allocate once, at
  construction, sized from config (band width, expected order count) —
  never magic numbers, see `book.hpp`'s constructor comment.
- **`EventSink` is a template parameter, everywhere, never a virtual
  base** — see `concepts.hpp`. A vtable indirection per fill is exactly
  the kind of cost that shows up as the top frame in a flamegraph.

## Validation

This is the section that matters most, per the project's own README
convention (see `SPEC.md`'s bundle index).

1. **17 golden scenarios, run against BOTH implementations from the same
   source file** (`tests/golden/scenarios.hpp`, instantiated as a C++
   template — not two copy-pasted test suites that drifted). Covers
   every named rule in the spec: partial fills, multi-level sweeps,
   price-time priority, modify-retains/loses-priority in both
   directions, IOC, FOK (accept and reject), post-only (accept and
   reject), iceberg refresh-to-back, self-trade prevention, cancel of a
   partial fill, market sweep, unknown-ID rejection, no-cross invariant.
2. **Differential fuzzing — the real proof of correctness.** A seeded
   PRNG drives `NaiveBook` and `FastBook` through identical random
   operation sequences (all 5 order types, cancel, modify, ~3% of prices
   deliberately outside FastBook's fast-path band to exercise its
   `std::map` fallback), asserting after every single op that event
   streams match exactly, full book state matches exactly, and
   `FastBook`'s own internal invariants hold. **100,000,000 ops, zero
   divergences** (Release); **1,000,000 ops clean under ASan+UBSan**
   (Debug/Clang). See `docs/RESULTS.md` for the full numbers and for a
   real bug this technique caught in its own harness (an O(n²) scaling
   issue in the fuzzer itself, fixed and documented).
3. **Debug-build invariant sweep** (`FastBook::debug_invariants_ok()`):
   best_bid < best_ask, level total_qty/order_count bookkeeping, FIFO
   ordering, pool free+live == capacity, bitset occupancy vs actual
   level state — asserted by the fuzzer, not just hoped for.

## What doesn't work / limitations

Stated specifically, because vague limitations sections are worthless:

- **No real market data.** The OFI research (M6) runs on a synthetic
  order-flow generator, explicitly labeled as such — this environment
  had no path to an authenticated broker session or an outbound
  WebSocket connection. The pipeline (replay → snapshot export → OFI
  regression with Newey-West SEs) is real and correct; the input isn't
  live market data. See `docs/RESULTS.md`'s M6 section for exactly what
  a real-data run would need.
- **No rapidcheck.** The differential fuzzer is hand-rolled (seeded
  `std::mt19937_64`, not rapidcheck), because rapidcheck wasn't
  available in this offline build environment. The property-testing
  *technique* is real and ran at 100M+ ops; what's missing is automatic
  shrinking of a failing case to a minimal repro.
- **No `perf stat` / flamegraph.** Both are Linux-specific; this was
  built and measured on Windows. Cache-miss and branch-misprediction
  counters are a documented gap.
- **Only one self-trade-prevention policy** (CancelNewest) is
  implemented, per the spec's "implement at least one" — the
  constructor accepts an `StpPolicy` parameter but asserts it's
  CancelNewest, rather than silently ignoring an unimplemented choice.
- **Hash map uses tombstone deletion with periodic compacting rehash,
  not backward-shift deletion** — simpler and safer to get right under
  time pressure; the tradeoff is an occasional O(capacity) rehash
  instead of guaranteed O(1) deletes. Documented in `hashmap.hpp`.

**Interview questions this prepares you for** are collected in
[`INTERVIEW_PREP.md`](INTERVIEW_PREP.md) alongside the concepts and
technique used to build this, with the reasoning behind each design
choice.

## License

[MIT](LICENSE)
