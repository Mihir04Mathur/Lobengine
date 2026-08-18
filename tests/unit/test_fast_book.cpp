// Golden scenarios run against FastBook — must pass identically to
// NaiveBook (test_naive_book.cpp). Band chosen wide relative to the test
// prices (all scenarios use prices in [90,110]) so the fast path is what's
// actually being exercised, not the out-of-band fallback.
#include <catch2/catch_amalgamated.hpp>
#include "lob/book.hpp"
#include "../golden/scenarios.hpp"

namespace {
struct FastBookDefault : lob::FastBook {
    FastBookDefault() : lob::FastBook(0, 1000, 1024) {}
};
}  // namespace

TEST_CASE("FastBook golden scenarios", "[fast][golden]") {
    lob::test::run_golden_scenarios<FastBookDefault>();
}
