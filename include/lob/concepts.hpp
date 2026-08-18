// concepts.hpp — the EventSink concept.
//
// Any type satisfying this concept can receive book events. Both books
// take their sink as a template parameter constrained by this concept —
// never as a virtual `EventSink&` base — so the compiler can inline the
// callback into the hot match loop instead of doing a vtable indirection
// per fill. See events.hpp for the payload types.
#pragma once

#include "lob/events.hpp"
#include <concepts>
#include <vector>

namespace lob {

template <typename S>
concept EventSink = requires(S s, const Trade& t, const BookUpdate& u, const Reject& r) {
    { s.on_trade(t) } -> std::same_as<void>;
    { s.on_update(u) } -> std::same_as<void>;
    { s.on_reject(r) } -> std::same_as<void>;
};

// A minimal recording sink used pervasively by tests, the differential
// fuzzer, and golden-scenario fixtures. Not on any hot path.
struct RecordingSink {
    std::vector<Trade> trades;
    std::vector<BookUpdate> updates;
    std::vector<Reject> rejects;

    void on_trade(const Trade& t) { trades.push_back(t); }
    void on_update(const BookUpdate& u) { updates.push_back(u); }
    void on_reject(const Reject& r) { rejects.push_back(r); }

    void clear() { trades.clear(); updates.clear(); rejects.clear(); }
};

}  // namespace lob
