# Interview Prep — everything this project teaches, as Q&A

This is not a summary of the code. It's the set of questions an
interviewer at a market-making or prop-trading firm will actually ask
about a limit order book project, with the answer you should be able to
give **on a whiteboard, without looking at the repo** — per the project
conventions' own rule: *"you must be able to re-derive every formula in
your repo on a whiteboard. If Claude Code writes it and you can't explain
why it's used there, delete it and write it yourself."* Read this,
close it, and try to answer each question cold. If you can't, go re-read
the referenced file — don't memorize this document, use it as a map back
to the code.

---

## Part 1 — Market microstructure fundamentals

### Q: What is price-time priority, and why is it "the invariant everything else serves"?

At a given price level, the order that arrived first fills first —
FIFO. Across price levels, better prices fill first (highest bid, lowest
ask). Every other rule in the book — modify semantics, iceberg refresh,
self-trade prevention — is really a rule about **when an order keeps or
loses its place in that FIFO queue.** If you understand price-time
priority as "a FIFO queue per price level, plus a rule for ordering the
price levels themselves," every other order type is just a variation on
"how does this order interact with that queue."

### Q: Why does reducing an order's quantity keep its priority, but increasing it (or changing price) loses it?

Because priority is a promise about **queue position**, and queue
position is a promise other participants are relying on. If you reduce
your size, you're taking away liquidity you already committed — the
orders behind you in the queue aren't worse off, they just get slightly
less to trade against. If you *increase* size or change price, you're
asking for a NEW commitment that didn't exist before at the front of the
queue — from the perspective of someone who arrived after your original
order, you skipping ahead of them for size you just decided to add would
be unfair. So: shrink = keep place, grow or reprice = go to the back,
equivalent to cancel + new order.

See `naive_book.hpp`'s `modify()` — the two-line comment right above the
branch spells out exactly this rule, and there's a golden scenario test
for each direction (`"modify down retains queue priority"` /
`"modify up loses queue priority"` / `"modify price loses queue
priority"` in `tests/golden/scenarios.hpp`).

### Q: Walk me through each order type and what makes it different.

| Type | Rule | Where it's tricky |
|---|---|---|
| Limit | Rest if not marketable, cross if marketable | The baseline everything else is a variation of |
| Market | Consume liquidity at ANY price until filled or book exhausted | Ignores price entirely — `crosses()` in `book.hpp` special-cases `OrderType::Market` to always return true |
| IOC | Fill what's available now, cancel the rest | The "rest" is silently discarded — no event for the cancelled remainder, see `naive_book.hpp`'s `taker_only` branch |
| FOK | Fill completely or reject entirely | Needs a **non-mutating pre-check pass** (`marketable_liquidity()`) before touching any state — you can't partially match and then discover you can't finish; that would violate all-or-nothing |
| Post-only | Reject if it would cross at all (maker-only) | Checked via `crosses_any()` BEFORE the matching loop even starts |
| Iceberg | Shows only a "clip" size; hidden reserve refills on exhaustion | The refill **goes to the back of the queue** — this is the #1 iceberg bug people get wrong, see below |

### Q: Why does an iceberg's refresh go to the back of the queue instead of keeping its priority?

Because the market only sees the DISPLAYED size. Other participants who
placed limit orders after your iceberg's original 200-share clip
appeared had no way to know you had 10,000 more shares hidden behind it
— they made their own queueing decisions based on visible information.
If your hidden reserve kept front-of-queue priority every time it
refreshed, you'd have an information advantage (secretly infinite
priority) that the visible order book doesn't disclose. Sending the
refresh to the back makes the hidden size behave, from a fairness
standpoint, like a brand new order — because from everyone else's
point of view, it effectively is one.

Code: `book.hpp`'s `match_against()`, the `if (o->qty_remaining == 0)`
branch — note it calls `list_remove` then `list_push_back` (not an
in-place requeue), and assigns a **fresh sequence number**
(`o->ts = next_seq_++`) before re-inserting.

### Q: What's self-trade prevention, and which policy did you implement?

Real venues prevent a single participant's own orders from crossing each
other (accidentally trading with yourself has weird tax, wash-trading,
and reporting implications, and it's usually just a bug on the
participant's side that no venue wants to also be blamed for). Three
common policies: **cancel-newest** (stop the incoming aggressor, leave
the resting order alone), **cancel-oldest** (cancel the resting order,
let the aggressor continue matching against the next order), and
**decrement-and-cancel** (both sides reduce by the overlapping amount).

This project implements **cancel-newest only**, and — important detail —
**enforces that at the type level**: the constructor takes an
`StpPolicy` parameter for documentation/API clarity, but `assert()`s it's
`CancelNewest`. Passing anything else is a loud failure, not a silently
wrong no-op. (`book.hpp` / `naive_book.hpp` constructors, and
`types.hpp`'s `StpPolicy` enum comment.)

### Q: Why is a real matching engine single-threaded per symbol?

Because price-time priority is fundamentally a **total ordering**
problem — every participant needs to agree on exactly one FIFO sequence
per price level, and the moment two threads can both be mutating that
sequence, you either need locks (which serialize the hot path anyway,
just with more overhead) or you accept a non-deterministic ordering
(which breaks the fairness guarantee the whole system exists to
provide). Real exchanges shard by symbol — each symbol's book is
single-threaded, and you get parallelism across symbols, not within one.
Saying "single-threaded is the correct answer, not a limitation" in an
interview is specifically what SPEC.md flags as the thing to say.

---

## Part 2 — Systems / low-latency C++

### Q: Why `int64_t` prices in ticks, never `double`?

Floating point can't represent most decimal fractions exactly (0.1 in
binary floating point is a repeating fraction, just like 1/3 in decimal).
Two representations of "the same" price computed via different
arithmetic paths can compare unequal. In a matching engine, a price
comparison is a **correctness-critical** operation — "is this order at
the same price level as that one" being wrong even one time in a billion
is a real-money bug. Converting to integer ticks (`price_in_ticks =
round(price / tick_size)`) once, at the system boundary, and using
integers everywhere after that eliminates the entire bug class. See
`types.hpp`'s comment on `Price`.

### Q: Why is `Order` exactly 64 bytes, and why does that matter?

64 bytes is one x86-64 cache line. Every field access during a matching
sweep touches this struct — if it's one cache line, that's one memory
fetch; if it spilled to two (say, 72 bytes), a sweep across N resting
orders could cost up to 2N cache-line fetches instead of N, and adjacent
orders in the pool could suffer **false sharing** (two orders on
different logical "owners" sharing a cache line, so writing to one
invalidates the other's cache line for no logical reason). `alignas(64)`
forces the compiler to pad/align the struct to guarantee this.

**The harder part: what did NOT fit, and why.** The original design
included a use-after-free generation counter and iceberg hidden-quantity
tracking directly on `Order` — that pushed it past 64 bytes. Both got
moved OUT: generation counters live in the **pool's slot metadata**
(`pool.hpp`), because a generation is a property of the *handle*, not
the *payload*. Iceberg hidden reserve lives in a **sparse side-table**
(`FastBook::iceberg_hidden_`, a plain `std::unordered_map`), because the
overwhelming majority of orders are NOT icebergs — paying 8 extra bytes
on every single order for a field 95% of orders never use is exactly
backwards. This is called **structure splitting** / hot-cold field
separation: keep the common case dense, push the rare case somewhere
else entirely. See `order.hpp`'s file header for the full reasoning, and
be ready to explain WHY each field is or isn't on the struct, not just
that it's 64 bytes.

### Q: What is a slab/pool allocator, and why not just `new`/`delete` each order?

A pool pre-allocates a fixed-size backing array (`std::vector<Order>`,
sized once at construction) plus a free-list of available indices.
`acquire()` pops an index off the free list; `release()` pushes it back.
Neither operation calls `malloc`/`new` — it's pure index arithmetic on
memory that's already there. This matters because `malloc` is not O(1)
in the way pointer arithmetic is: it has to find a free block, possibly
split one, update allocator metadata, and on a hot path that runs
millions of times a second, that variance shows up directly in your p99
latency.

### Q: What's the use-after-free bug a naive pool has, and how do generation counters fix it?

Naive version: a pool is just a free-list of indices. You `acquire()`
slot 5, get a pointer/handle to it, do something with it, then someone
else `cancel()`s that same order and the slot goes back to the free
list. A NEW order then `acquire()`s slot 5. If your original code is
still holding onto that first handle (say, you cached it before the
cancel happened, maybe in a stale iterator or a delayed callback) and
dereferences it, **you now silently read or write a completely
different order's data** — no crash, no error, just quietly wrong
behavior that's brutal to debug because the bug is in the caller's
timing, not in the pool itself.

Fix: every slot has a `generation` counter, bumped every time the slot
is `release()`d. A `Handle{index, generation}` is only valid if its
generation matches the slot's CURRENT generation. `pool.get(stale_handle)`
returns `nullptr` instead of a pointer to someone else's order. This
converts a silent-data-corruption bug into a loud, obvious
null-pointer-check failure. See `pool.hpp`'s file header and
`test_pool.cpp`'s `"Pool generation counter rejects use-after-recycle"`
test for a worked example.

### Q: Why not `std::unordered_map<OrderId, Order*>`?

`std::unordered_map` is node-based: every insert is a heap allocation
(one node per entry), and even after finding the right bucket, you're
chasing a pointer to a separately-allocated node — two cache misses
where you could have one. **Open addressing** stores keys and values
directly in a flat array; probing for a key is a linear scan over
contiguous memory, which is exactly what the CPU's hardware prefetcher
is good at. `hashmap.hpp`'s `OrderIdMap` does this: linear probing with a
`splitmix64`-style hash finalizer (needed because caller-assigned order
IDs are often sequential, which would otherwise cluster badly after
masking to a power-of-two table size).

### Q: How do you delete from an open-addressing hash table without breaking it?

You can't just clear the slot — later entries that probed PAST that slot
(because it was occupied when they were inserted) would become
unfindable, since a `find()` stops at the first empty slot it sees. Two
fixes: **tombstones** (mark deleted slots specially so probing continues
through them, but they accumulate over time and degrade probe length —
`hashmap.hpp` handles this with a periodic **compacting rehash** once
tombstones exceed a quarter of capacity) or **backward-shift deletion**
(shift subsequent entries back to fill the hole, no tombstones needed,
but the shift logic is fiddly to get exactly right). This project uses
tombstones deliberately — simpler to verify correct under time
pressure, at the cost of an occasional O(capacity) rehash. Documented as
a real, disclosed tradeoff in the file header and `docs/RESULTS.md` —
being able to say "I chose the simpler-but-slightly-worse option and
here's exactly why" is a good interview answer; pretending you
implemented the harder thing when you didn't is not.

### Q: What is a bitset occupancy index for, and how does `std::countr_zero` make it O(1)?

`LevelBand` needs "what's the best (or next) occupied price level" to be
fast — that's the operation the whole book depends on for every match.
A naive answer is "linearly scan the array looking for a non-empty
level," which is O(band size) in the worst case. Instead, a parallel
bitset (one bit per price offset, packed into 64-bit words) tracks
occupancy. `std::countr_zero(word)` returns the position of the
lowest set bit in a single CPU instruction (`tzcnt`/`bsf`) — so finding
the next occupied level within the SAME 64-price window as your current
position is one instruction, not up to 64 comparisons. Only when that
word is entirely zero do you fall through to scanning subsequent words
— see `price_level.hpp`'s `scan_from()`.

### Q: Why is `EventSink` a template parameter instead of a virtual base class?

A virtual call costs a vtable lookup (one extra memory indirection) AND
defeats branch prediction/inlining — the compiler can't inline a
function it doesn't know the concrete type of at compile time. In a
matching loop that might call `sink.on_trade()` many times per
aggressive order, that per-call overhead adds up, and profilers
(`perf record` → flamegraph) reliably show virtual dispatch as a hot
frame in exactly this kind of code. Templating the sink (constrained by
the `EventSink` C++20 concept in `concepts.hpp`) lets the compiler
generate a specialized, fully-inlined version of the matching function
for each concrete sink type used — the callback effectively disappears
into the loop.

### Q: Why does `FastBook` need a "band" and a fallback, instead of just... handling any price?

Prices are conceptually unbounded but a flat array needs bounds. The fix
is to keep a fixed band `[min_price, max_price]` around a reference
price (sized from expected volatility), giving O(1) array-index lookup
for the overwhelming majority of realistic orders, and fall back to a
`std::map` (the exact structure `NaiveBook` uses for everything) for the
rare order priced outside that band. This is realistic, not a
simplification: real venues have **circuit-breaker limits** — an order
10x away from the last price literally cannot trade on a real exchange
either. See `price_level.hpp`'s `LevelBand` file header.

---

## Part 3 — Testing & verification methodology

### Q: What is differential testing, and why is it "worth more than fifty unit tests"?

You write TWO independent implementations of the same specification —
one optimized for obvious correctness (`NaiveBook`, `std::map` +
`std::list`), one optimized for speed (`FastBook`) — then generate random
input and assert both produce identical output. A hand-written unit test
only checks scenarios you thought to write. A differential fuzzer
explores the space of possible inputs mechanically and will find the
scenario you DIDN'T think of. This project ran **100,000,000** random
operations with zero divergence, and separately verified a 1,000,000-op
run clean under AddressSanitizer + UndefinedBehaviorSanitizer — see
`tests/property/test_differential.cpp` and `docs/RESULTS.md`.

### Q: What exactly gets compared after each fuzzed operation, and why three different checks?

1. **Event streams** (`sa.trades == sb.trades`, etc.) — not just "did
   the book end up the same," but "did it get there the same way": same
   trades, same fills, same rejects, in the same order.
2. **Full book state** (`full_state()`) — every price level, every
   order, in FIFO order, as a comparable `StateDump`. This catches bugs
   that don't show up in the event stream of the CURRENT operation but
   corrupt state that only manifests later (e.g., a stale pointer that
   silently links the wrong two orders).
3. **`FastBook`'s own internal invariants** (`debug_invariants_ok()`) —
   best_bid < best_ask, level bookkeeping, FIFO ordering, pool
   accounting, bitset-vs-occupancy consistency. This catches internal
   corruption even in the rare case where it happens not to be
   externally observable in `full_state()` yet.

### Q: Why doesn't the fuzzer use the caller-supplied order timestamp for FIFO priority?

Because the fuzzer deliberately generates ADVERSARIAL timestamps
(duplicates, zeros, out-of-order values) to stress-test the engine. If
FIFO tie-breaking depended on that timestamp, `NaiveBook` and `FastBook`
could legitimately disagree about which of two same-timestamp orders
goes first — and neither would be "wrong," which would make the
differential test **flaky** (fails sometimes, for no real bug) instead
of **meaningful**. The fix: each book assigns its OWN internal monotonic
sequence number at acceptance time, ignoring the caller's timestamp for
ordering purposes entirely. Since both books process the identical
operation sequence in the identical order, their internal counters stay
in lockstep. This is a specific, non-obvious gotcha in differential
testing methodology, and stating it explicitly is a strong interview
answer. See `naive_book.hpp`'s "ORDERING KEY DESIGN NOTE."

### Q: Tell me about a real bug this project's testing found — in the tests themselves.

The first version of the differential fuzzer compared full book state
after EVERY operation. `full_state()` costs O(live order count), so
comparing it every op made the whole fuzzer **O(n²)** as the book
accumulated resting orders over a long run — measured concretely: 200,000
ops took 285 seconds (702 ops/sec), a full order of magnitude slower
per-op than a 10,000-op run moments earlier, purely because the book had
grown in the meantime.

The first fix (sample state checks every 200 ops instead of every op)
helped but didn't solve the root cause: cancel/modify targets were
picked uniformly from every order ID ever issued, so as history grew,
most "cancels" landed on already-filled-or-cancelled orders (a harmless
but wasted `UnknownOrderId` reject), and the live book kept growing
regardless. **The actual fix** was tracking true liveness — a
`LiveIdSet` that mirrors exactly which orders the reference book
currently has resting, updated from the reference book's own emitted
events, with cancel/modify targets sampled from THAT set. Net effect:
**2,000,000 ops in 0.85 seconds — about a 280x throughput improvement**,
turning "10M ops would take hours" into "100M ops in 51 seconds." This
is a good story for "tell me about a time you found and fixed a
performance bug" — it has a wrong hypothesis (sampling alone would fix
it), a measurement that disproved the hypothesis, and a root-cause fix.

### Q: What's the difference between what you built and what "real" property-based testing (rapidcheck/hypothesis) gives you?

A seeded PRNG generating random operation sequences is the core
technique either way, and it's what's here — any failure reproduces
deterministically from the printed seed and operation index. What's
**not** here is automatic **shrinking**: rapidcheck, when it finds a
failing 500,000-operation sequence, automatically searches for a much
smaller sequence that still fails (e.g., "these 4 operations, in this
order, are sufficient to reproduce the bug"), which turns debugging from
"stare at half a million operations" into "stare at four." This is an
honestly disclosed gap, not a claimed feature — see `docs/RESULTS.md`'s
M3 section.

### Q: Why benchmark percentiles instead of average latency?

Because "average" hides exactly the thing you care about in a low-
latency system: tail behavior. If 99% of your operations take 50ns and
1% take 50 microseconds (a 1000x outlier — plausible from something like
an occasional hash-table rehash or a page fault), the average might
look like a fine ~550ns, completely hiding that 1-in-100 operations is
catastrophically slower. p50/p90/p99/p99.9/max show you the actual
shape of the distribution, including the tail that matters for
worst-case SLA reasoning. See `bench_ops.cpp` and SPEC.md §6.

### Q: You measured that `steady_clock` overhead was larger than some of your operations. What does that mean and what did you do about it?

`measure_clock_overhead_ns()` timed 100,000 back-to-back
`steady_clock::now()` call pairs and found a ~100ns median overhead on
this machine. Since some `FastBook` operations genuinely cost well under
100ns, wrapping each one in its own pair of timer calls means you're
mostly measuring the TIMER, not the operation — the reported p50 is a
floor set by measurement overhead, not the true cost. The fix used here:
a **batched** measurement (one timer pair around 300,000 operations,
divided by 300,000) sidesteps per-call overhead entirely, at the cost of
losing the percentile distribution (it's an average — the metric the
previous answer says not to trust, kept here ONLY because it isolates
timer overhead, and labeled clearly as such). The more correct real-world
fix, not implemented here, is `rdtscp` with a separately-calibrated and
subtracted overhead constant. Documented honestly in `docs/RESULTS.md`
instead of quietly reporting a misleadingly-precise number.

---

## Part 4 — The research layer (Order Flow Imbalance)

### Q: What is Order Flow Imbalance, in plain English?

It's a way to measure "net buying or selling pressure" using ONLY the
best bid/ask price and size — no trade data needed. The intuition: if
the best bid size increases, or the best bid PRICE rises, that's buying
pressure. If the best ask size increases, or the best ask price falls,
that's selling pressure. OFI combines both effects (price-level changes
AND size changes at the same level) into one number per book update,
then sums it over a time interval.

### Q: Write the OFI formula and explain each term.

```
e_n = 1[P^b_n ≥ P^b_{n-1}]·q^b_n − 1[P^b_n ≤ P^b_{n-1}]·q^b_{n-1}
    − 1[P^a_n ≤ P^a_{n-1}]·q^a_n + 1[P^a_n ≥ P^a_{n-1}]·q^a_{n-1}
```
`P^b, q^b` = best bid price/size; `P^a, q^a` = best ask price/size; `n`
and `n-1` are consecutive book snapshots. The indicator functions (the
`1[...]` terms) are the whole trick: they let you correctly attribute
BOTH "the bid rose" and "the bid size grew at the same price" as buying
pressure, and correctly attribute "the bid fell" or "the bid size
shrank" as reduced buying pressure, without needing separate formulas
for each case. Sum `e_n` over however many book updates happened in your
time bucket to get `OFI_t` for that interval. Implementation:
`research/ofi.py`'s `compute_ofi()` — note it's fully vectorized with
numpy (`np.where`), not a Python loop, because this runs over millions
of rows.

### Q: Why is a high "contemporaneous" R² (regressing THIS interval's price change on THIS interval's OFI) not a trading signal?

Because OFI, by construction, measures the very pressure that MOVED the
price in that same interval — it's close to definitionally correlated
with the price change, the same way "how far did the ball fall" and
"how long was it in the air" being correlated doesn't mean one predicts
the other in a useful sense; they're both just describing the same
physical event. A high contemporaneous R² tells you OFI is a good
DESCRIPTION of how price formed. It tells you nothing about whether you
could have traded profitably on it, because you can't act on this
interval's order flow before this interval's price has already moved.

### Q: So what SHOULD you regress, to test whether it's actually a signal?

**Predictive**: regress the NEXT interval's price change on THIS
interval's OFI (`dmid_{t+1}` on `OFI_t`). This tests "does knowing past
order flow help forecast the future," which is the only version of the
question that matters for trading. This project's measured result:
predictive R² is smaller than contemporaneous R² at every bucket size
tested (0.03–0.07 in-sample), and at the coarsest bucket size tested,
**goes negative out-of-sample (-0.005)** — meaning the fitted
relationship does WORSE than just predicting the average, on data it
wasn't fit on. That's the honest, useful finding. See
`research/ofi.py`'s `run_for_bucket_size()` and `docs/RESULTS.md`'s M6
section.

### Q: Why Newey-West (HAC) standard errors instead of plain OLS standard errors?

Plain OLS assumes each observation's error term is independent of the
others. Financial returns (and OFI itself) are **autocorrelated** — this
interval's value is correlated with the next few intervals', because
market activity has persistence (a large order doesn't instantly and
completely dissipate its effect in one snapshot). If you ignore that
autocorrelation, OLS standard errors are **understated** — they'll tell
you a relationship is more statistically significant than it actually
is, because they're implicitly assuming you have more independent
information than you really do. Newey-West (HAC — heteroskedasticity
and autocorrelation consistent) standard errors correct for this by
explicitly modeling correlation across a number of lags. Implementation:
`statsmodels`' `OLS(...).fit(cov_type="HAC", cov_kwds={"maxlags": ...})`
in `research/ofi.py`'s `hac_regression()`, with the lag count chosen by
the common `n^(1/4)` rule of thumb.

### Q: What does "out-of-sample" mean here and why does it matter more than in-sample R²?

In-sample R² is measured on the SAME data the model was fit to — a model
can always fit its own training data at least as well as a naive
baseline, even if the "relationship" it found is pure noise that happens
to correlate in that specific sample (overfitting). Out-of-sample R² fits
the model on an earlier chunk of data (this project uses the first 70%)
and evaluates it on LATER, unseen data (the last 30%) it never touched
during fitting. If a relationship is real, it should generalize to new
data; if it's noise, out-of-sample performance degrades toward (or below)
zero, exactly as happened here at the 200-event bucket size. This is the
single most important discipline in any signal-research claim, and
"I checked out-of-sample" is a load-bearing phrase in a quant interview.

---

## Part 5 — The most likely single interview question, answered directly

### Q: "Walk me through your project."

*A structure that hits every point above in under 90 seconds:*

"I built a single-threaded, allocation-free limit order book matching
engine in C++20 — price-time priority, all five common order types, and
the modify/iceberg/self-trade-prevention rules that are easy to get
subtly wrong. The core design decision is that I built TWO
implementations: a deliberately naive `std::map`+`std::list` reference,
and an optimized version using a slab pool allocator, an open-addressing
hash map, and a flat bitset-indexed price array. I differentially
fuzz-tested them against each other over 100 million random operations
with zero divergence, and separately verified a clean run under
AddressSanitizer and UndefinedBehaviorSanitizer. The headline
performance number isn't raw insert speed — it's that `modify()` is O(1)
in my version versus O(level depth) in the reference, which measured out
to a 585x difference at the median on a moderately deep book. I also
built a small research layer on top: I fed synthetic order flow through
the real engine, exported book snapshots, and computed Order Flow
Imbalance with Newey-West standard errors — and the useful finding
there wasn't the high contemporaneous R², which is basically definitional,
it was that predictive R² was much smaller and actually went negative
out-of-sample at coarser time buckets, which is the honest answer to
'is this a tradeable signal.'"

That's the whole project in one breath, and every sentence in it links
to a question above you should be ready to go deeper on.
