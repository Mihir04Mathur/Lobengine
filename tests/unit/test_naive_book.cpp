// Golden scenarios run against the reference implementation. This is the
// "obviously correct" oracle — if a scenario fails here, the scenario
// itself (or the spec's understanding of it) is wrong, not the fast path.
#include <catch2/catch_amalgamated.hpp>
#include "lob/reference/naive_book.hpp"
#include "../golden/scenarios.hpp"

TEST_CASE("NaiveBook golden scenarios", "[naive][golden]") {
    lob::test::run_golden_scenarios<lob::ref::NaiveBook>();
}
