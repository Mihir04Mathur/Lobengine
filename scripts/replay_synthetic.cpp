// replay_synthetic.cpp — feeds a synthetic order flow through the REAL
// FastBook engine and exports L2 snapshots for the OFI study
// (research/ofi.py). SPEC.md §7 lists four data source options in
// priority order; #1 (Kite historical data) and #2 (live Kite WebSocket
// depth capture) both require a funded/authenticated broker session this
// environment doesn't have, and #3 (public crypto order book feeds) needs
// an outbound WebSocket connection this sandboxed session doesn't have
// either. This is explicitly option #4: "synthetic order flow from a
// Poisson/Hawkes process model for engine testing only" — used here
// exactly as scoped, for engine/research-pipeline validation, NOT
// presented as a market-data result. See docs/RESULTS.md for the honest
// framing of what this can and cannot claim.
//
// Simulation: a latent "fair value" follows a discrete random walk.
// Limit orders arrive (Poisson-ish via fixed-probability-per-tick) at
// prices distributed around the CURRENT best quotes with a spread bias;
// market/IOC orders arrive less often and consume liquidity in the
// direction of a weak, decaying signal correlated with recent order flow
// (a crude momentum trader) plus pure noise. This is intentionally a
// TOY generator: the point is to produce a real, non-degenerate book
// that the engine actually processes, not to model real markets.
#include "lob/book.hpp"
#include "lob/concepts.hpp"

#include <random>
#include <fstream>
#include <string>
#include <cstdio>
#include <cstdlib>

using namespace lob;

int main(int argc, char** argv) {
    int n_events = 200000;
    uint64_t seed = 1;
    std::string out_path = "snapshots.csv";
    if (argc > 1) n_events = std::atoi(argv[1]);
    if (argc > 2) seed = std::strtoull(argv[2], nullptr, 10);
    if (argc > 3) out_path = argv[3];

    std::mt19937_64 rng(seed);
    auto uni = [&](double lo, double hi) { return std::uniform_real_distribution<double>(lo, hi)(rng); };
    auto uni_i = [&](int64_t lo, int64_t hi) { return std::uniform_int_distribution<int64_t>(lo, hi)(rng); };

    FastBook book(0, 200000, 500000);
    RecordingSink sink;

    // Seed the book with a two-sided starting ladder so it isn't empty.
    Price fair_value = 100000;  // ticks; e.g. 1000.00 with tick=0.01
    OrderId next_id = 1;
    for (int i = 1; i <= 20; ++i) {
        book.add(NewOrder{next_id++, fair_value - i, 10 + (i % 5), 0, Side::Buy, OrderType::Limit, 1}, sink);
        book.add(NewOrder{next_id++, fair_value + i, 10 + (i % 5), 0, Side::Sell, OrderType::Limit, 1}, sink);
        sink.clear();
    }

    std::ofstream out(out_path);
    out << "ts,best_bid,bid_qty,best_ask,ask_qty\n";

    double momentum = 0.0;  // crude persistent signal, decays each step
    for (int t = 0; t < n_events; ++t) {
        sink.clear();

        // Fair value random walk (drives where new limit orders cluster).
        if (uni(0, 1) < 0.05) fair_value += (uni(0, 1) < 0.5) ? -1 : 1;

        double p = uni(0, 1);
        if (p < 0.75) {
            // Limit order near the current touch, biased toward fair_value.
            Side side = (uni(0, 1) < 0.5) ? Side::Buy : Side::Sell;
            Price base = (side == Side::Buy) ? book.best_bid() : book.best_ask();
            if (base == kInvalidPrice) base = fair_value;
            Price offset = uni_i(-3, 3);
            Price px = base + offset;
            Qty qty = uni_i(1, 30);
            book.add(NewOrder{next_id++, px, qty, 0, side, OrderType::Limit, static_cast<uint32_t>(uni_i(1, 20))}, sink);
        } else if (p < 0.88) {
            // Cancel a resting order (approximate: try a recent id; a
            // miss is a harmless, correctly-handled UnknownOrderId reject).
            OrderId target = (next_id > 50) ? static_cast<OrderId>(uni_i(
                static_cast<int64_t>(next_id) - 50, static_cast<int64_t>(next_id) - 1)) : 1;
            book.cancel(target, sink);
        } else {
            // Aggressive IOC: direction weighted by momentum + noise —
            // this is the deliberate, weak, decaying signal that makes
            // predictive R² small but nonzero, and contemporaneous R²
            // large (the IOC IS the thing that moves the book).
            double signal = momentum + uni(-1, 1);
            Side side = (signal >= 0) ? Side::Buy : Side::Sell;
            Qty qty = uni_i(5, 40);
            Price px = (side == Side::Buy) ? fair_value + 50 : fair_value - 50;  // marketable
            book.add(NewOrder{next_id++, px, qty, 0, side, OrderType::IOC, static_cast<uint32_t>(uni_i(1, 20))}, sink);
            momentum = 0.7 * momentum + 0.3 * (side == Side::Buy ? 1.0 : -1.0);
        }
        momentum *= 0.9;  // decay

        Price bb = book.best_bid(), ba = book.best_ask();
        Qty bq = (bb != kInvalidPrice) ? book.depth_at(Side::Buy, bb) : 0;
        Qty aq = (ba != kInvalidPrice) ? book.depth_at(Side::Sell, ba) : 0;
        out << t << "," << bb << "," << bq << "," << ba << "," << aq << "\n";
    }

    std::printf("wrote %d snapshots to %s\n", n_events, out_path.c_str());
    return 0;
}
