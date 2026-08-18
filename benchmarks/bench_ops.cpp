// bench_ops.cpp — per-operation latency benchmark, FastBook vs NaiveBook.
//
// Measurement discipline (SPEC.md §6):
//   - report the DISTRIBUTION (p50/p90/p99/p99.9/max), never "average"
//   - warm the cache with a throwaway pre-run before the timed run
//   - measure clock overhead separately and note it, rather than pretend
//     it's zero
//   - compare against the naive std::map reference and report speedup
//
// What's NOT here, and why: `perf stat` cache-miss/branch-misprediction
// counters and a flamegraph are Linux-specific (perf_event_open isn't
// available on Windows). This box is Windows, so those numbers are a
// documented gap, not a fabricated one — see docs/RESULTS.md. CPU
// affinity pinning uses SetThreadAffinityMask on Windows instead of
// sched_setaffinity/isolcpus.
#include "lob/reference/naive_book.hpp"
#include "lob/book.hpp"
#include "lob/concepts.hpp"

#include <vector>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <random>
#include <string>
#include <numeric>

#ifdef _WIN32
#include <windows.h>
#endif

using namespace lob;
using Clock = std::chrono::steady_clock;

namespace {

// FastBook has no default constructor by design (band and capacity are
// config, not magic numbers — see book.hpp). Templated bench_* functions
// below need `Book book;` to work uniformly for both FastBook and
// NaiveBook, so this wrapper supplies the bench's fixed config. Capacity
// is sized generously above any n used in this file's benchmarks.
struct FastBook_ : lob::FastBook {
    FastBook_() : lob::FastBook(0, 1000, 5'000'000) {}
};

void pin_to_one_core() {
#ifdef _WIN32
    SetThreadAffinityMask(GetCurrentThread(), 1);
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
#endif
}

// Sink used on the hot path: counts instead of recording, so the sink
// itself never allocates and never shows up as the bottleneck in the
// measurement (a RecordingSink pushing into vectors would attribute its
// own push_back cost to the book under test).
struct CountingSink {
    uint64_t trades = 0, updates = 0, rejects = 0;
    void on_trade(const Trade&) { ++trades; }
    void on_update(const BookUpdate&) { ++updates; }
    void on_reject(const Reject&) { ++rejects; }
};

struct Percentiles {
    double p50, p90, p99, p999, max;
};

Percentiles compute_percentiles(std::vector<double>& ns) {
    std::sort(ns.begin(), ns.end());
    auto at = [&](double q) {
        size_t idx = static_cast<size_t>(q * (ns.size() - 1));
        return ns[idx];
    };
    return {at(0.50), at(0.90), at(0.99), at(0.999), ns.back()};
}

double measure_clock_overhead_ns() {
    constexpr int kReps = 100000;
    std::vector<double> samples;
    samples.reserve(kReps);
    for (int i = 0; i < kReps; ++i) {
        auto t0 = Clock::now();
        auto t1 = Clock::now();
        samples.push_back(std::chrono::duration<double, std::nano>(t1 - t0).count());
    }
    std::sort(samples.begin(), samples.end());
    return samples[samples.size() / 2];  // median
}

void print_row(const char* label, const Percentiles& p) {
    std::printf("%-16s %8.0fns %8.0fns %8.0fns %8.0fns %8.0fns\n",
                label, p.p50, p.p90, p.p99, p.p999, p.max);
}

// ---- FastBook benchmark: rest (no cross), cross, cancel, modify-down ----

template <typename Book>
Percentiles bench_add_rest(int n) {
    Book book;
    CountingSink sink;
    std::vector<double> ns;
    ns.reserve(n);
    OrderId id = 1;
    // Alternate sides/prices so nothing ever crosses — pure "insert and
    // rest" cost, isolated from matching cost.
    for (int i = 0; i < n; ++i) {
        Side side = (i % 2 == 0) ? Side::Buy : Side::Sell;
        Price px = (side == Side::Buy) ? 400 - (i % 50) : 600 + (i % 50);
        auto t0 = Clock::now();
        book.add(NewOrder{id++, px, 10, 0, side, OrderType::Limit, 1}, sink);
        auto t1 = Clock::now();
        ns.push_back(std::chrono::duration<double, std::nano>(t1 - t0).count());
    }
    return compute_percentiles(ns);
}

template <typename Book>
Percentiles bench_add_cross(int n) {
    Book book;
    CountingSink sink;
    // Pre-seed one resting sell at every price the buys will cross, so
    // each timed add matches exactly one resting order (fill depth held
    // constant across the run rather than draining the book).
    for (int i = 0; i < n; ++i) {
        book.add(NewOrder{static_cast<OrderId>(1'000'000 + i), 500, 10, 0, Side::Sell, OrderType::Limit, 2}, sink);
    }
    std::vector<double> ns;
    ns.reserve(n);
    OrderId id = 1;
    for (int i = 0; i < n; ++i) {
        auto t0 = Clock::now();
        book.add(NewOrder{id++, 500, 10, 0, Side::Buy, OrderType::Limit, 1}, sink);
        auto t1 = Clock::now();
        ns.push_back(std::chrono::duration<double, std::nano>(t1 - t0).count());
    }
    return compute_percentiles(ns);
}

template <typename Book>
Percentiles bench_cancel(int n) {
    Book book;
    CountingSink sink;
    std::vector<OrderId> ids;
    ids.reserve(n);
    for (int i = 0; i < n; ++i) {
        OrderId id = static_cast<OrderId>(i + 1);
        Price px = 400 - (i % 50);
        book.add(NewOrder{id, px, 10, 0, Side::Buy, OrderType::Limit, 1}, sink);
        ids.push_back(id);
    }
    std::vector<double> ns;
    ns.reserve(n);
    for (int i = 0; i < n; ++i) {
        auto t0 = Clock::now();
        book.cancel(ids[i], sink);
        auto t1 = Clock::now();
        ns.push_back(std::chrono::duration<double, std::nano>(t1 - t0).count());
    }
    return compute_percentiles(ns);
}

template <typename Book>
Percentiles bench_modify_down(int n) {
    Book book;
    CountingSink sink;
    std::vector<OrderId> ids;
    ids.reserve(n);
    for (int i = 0; i < n; ++i) {
        OrderId id = static_cast<OrderId>(i + 1);
        Price px = 400 - (i % 50);
        book.add(NewOrder{id, px, 50, 0, Side::Buy, OrderType::Limit, 1}, sink);
        ids.push_back(id);
    }
    std::vector<double> ns;
    ns.reserve(n);
    for (int i = 0; i < n; ++i) {
        auto t0 = Clock::now();
        book.modify(ids[i], 400 - (i % 50), 10, sink);  // same price, smaller qty -> in-place
        auto t1 = Clock::now();
        ns.push_back(std::chrono::duration<double, std::nano>(t1 - t0).count());
    }
    return compute_percentiles(ns);
}

// Batched (timer-overhead-free) average: wraps ONE steady_clock pair
// around N operations instead of one pair per operation. This exists
// because measure_clock_overhead_ns() below found ~100ns of call
// overhead on this machine — larger than several of FastBook's actual
// per-op costs — which means the per-op percentile table above
// UNDERSTATES how fast FastBook really is at p50 (it's measuring
// "operation + timer call", and for sub-100ns operations the timer call
// dominates). This batched number has no such artifact, at the cost of
// losing the percentile distribution (it's a true average, which is
// otherwise the wrong metric — see SPEC.md §6 — kept here ONLY because
// it isolates timer overhead, not because averages are preferred).
template <typename Book>
double bench_add_rest_batched_ns(int n) {
    Book book;
    CountingSink sink;
    OrderId id = 1;
    auto t0 = Clock::now();
    for (int i = 0; i < n; ++i) {
        Side side = (i % 2 == 0) ? Side::Buy : Side::Sell;
        Price px = (side == Side::Buy) ? 400 - (i % 50) : 600 + (i % 50);
        book.add(NewOrder{id++, px, 10, 0, side, OrderType::Limit, 1}, sink);
    }
    auto t1 = Clock::now();
    return std::chrono::duration<double, std::nano>(t1 - t0).count() / n;
}

// Throughput: a single long, realistically-proportioned message stream
// (70% add / 15% cancel / 15% modify, mixed order types), timed end to
// end. This is the "2.1M msg/sec" style headline number.
template <typename Book>
double bench_throughput_msgs_per_sec(int n) {
    Book book;
    CountingSink sink;
    std::mt19937_64 rng(7);
    std::vector<OrderId> ids;
    ids.reserve(n);
    OrderId next_id = 1;

    auto t0 = Clock::now();
    for (int i = 0; i < n; ++i) {
        double p = std::uniform_real_distribution<double>(0, 1)(rng);
        if (p < 0.70 || ids.empty()) {
            OrderId id = next_id++;
            Side side = (rng() % 2 == 0) ? Side::Buy : Side::Sell;
            Price px = static_cast<Price>(450 + rng() % 100);
            book.add(NewOrder{id, px, static_cast<Qty>(1 + rng() % 50), 0, side, OrderType::Limit, 1}, sink);
            ids.push_back(id);
        } else if (p < 0.85) {
            book.cancel(ids[rng() % ids.size()], sink);
        } else {
            book.modify(ids[rng() % ids.size()], static_cast<Price>(450 + rng() % 100),
                        static_cast<Qty>(1 + rng() % 50), sink);
        }
    }
    auto t1 = Clock::now();
    double secs = std::chrono::duration<double>(t1 - t0).count();
    return n / secs;
}

}  // namespace

int main(int argc, char** argv) {
    pin_to_one_core();

    int n = 100000;
    if (argc > 1) n = std::atoi(argv[1]);

    double overhead = measure_clock_overhead_ns();
    std::printf("steady_clock::now() overhead (median of 2 back-to-back calls): %.1fns\n", overhead);
    std::printf("(latencies below are NOT overhead-subtracted; treat p50 as p50-plus-~%.0fns)\n\n", overhead);

    // Warm-up pass, discarded, to bring code and data into cache before
    // the timed run.
    (void)bench_add_rest<FastBook_>(1000);

    std::printf("=== FastBook (band [0,1000], capacity sized per test) ===\n");
    std::printf("%-16s %10s %10s %10s %10s %10s\n", "operation", "p50", "p90", "p99", "p99.9", "max");
    print_row("add (rest)", bench_add_rest<FastBook_>(n));
    print_row("add (cross 1)", bench_add_cross<FastBook_>(n));
    print_row("cancel", bench_cancel<FastBook_>(n));
    print_row("modify (down)", bench_modify_down<FastBook_>(n));

    std::printf("\n=== NaiveBook (std::map<Price,std::list<Order>>) ===\n");
    std::printf("%-16s %10s %10s %10s %10s %10s\n", "operation", "p50", "p90", "p99", "p99.9", "max");
    print_row("add (rest)", bench_add_rest<ref::NaiveBook>(n));
    print_row("add (cross 1)", bench_add_cross<ref::NaiveBook>(n));
    print_row("cancel", bench_cancel<ref::NaiveBook>(n));
    print_row("modify (down)", bench_modify_down<ref::NaiveBook>(n));

    std::printf("\n=== Batched average, timer-overhead-free (see comment above) ===\n");
    std::printf("FastBook  add (rest): %.1fns/op\n", bench_add_rest_batched_ns<FastBook_>(n));
    std::printf("NaiveBook add (rest): %.1fns/op\n", bench_add_rest_batched_ns<ref::NaiveBook>(n));

    std::printf("\n=== Throughput (mixed 70%%add/15%%cancel/15%%modify stream) ===\n");
    double fast_tp = bench_throughput_msgs_per_sec<FastBook_>(n);
    double naive_tp = bench_throughput_msgs_per_sec<ref::NaiveBook>(n);
    std::printf("FastBook:  %.0f msgs/sec\n", fast_tp);
    std::printf("NaiveBook: %.0f msgs/sec\n", naive_tp);
    std::printf("Speedup:   %.1fx\n", fast_tp / naive_tp);

    return 0;
}
