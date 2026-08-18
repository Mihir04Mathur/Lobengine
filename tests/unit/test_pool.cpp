#include <catch2/catch_amalgamated.hpp>
#include "lob/pool.hpp"
#include <vector>

using lob::Pool;
using lob::Handle;

TEST_CASE("Pool acquire/release basic lifecycle", "[pool]") {
    Pool<int> pool(4);
    REQUIRE(pool.capacity() == 4);
    REQUIRE(pool.live_count() == 0);
    REQUIRE(pool.free_count() == 4);

    auto h1 = pool.acquire();
    REQUIRE(h1.has_value());
    *pool.get(*h1) = 42;
    REQUIRE(pool.live_count() == 1);
    REQUIRE(*pool.get(*h1) == 42);

    pool.release(*h1);
    REQUIRE(pool.live_count() == 0);
    REQUIRE(pool.get(*h1) == nullptr);  // stale handle rejected after release
}

TEST_CASE("Pool exhaustion returns nullopt, never overallocates", "[pool]") {
    Pool<int> pool(2);
    auto a = pool.acquire();
    auto b = pool.acquire();
    REQUIRE(a.has_value());
    REQUIRE(b.has_value());
    auto c = pool.acquire();
    REQUIRE_FALSE(c.has_value());
}

TEST_CASE("Pool generation counter rejects use-after-recycle", "[pool]") {
    // This is the core correctness property of the whole design: a
    // handle captured before a slot was recycled must never resolve to
    // the new occupant. See pool.hpp's file header for why this matters.
    Pool<int> pool(1);
    auto h1 = pool.acquire();
    *pool.get(*h1) = 1;
    pool.release(*h1);

    auto h2 = pool.acquire();  // recycles the same slot index
    REQUIRE(h2->index == h1->index);
    REQUIRE(h2->generation != h1->generation);
    *pool.get(*h2) = 2;

    REQUIRE(pool.get(*h1) == nullptr);   // stale handle: rejected
    REQUIRE(*pool.get(*h2) == 2);        // fresh handle: valid
}

TEST_CASE("Pool recycled slots are reused, capacity never grows", "[pool]") {
    Pool<int> pool(3);
    std::vector<Handle> live;
    for (int i = 0; i < 3; ++i) live.push_back(*pool.acquire());
    REQUIRE_FALSE(pool.acquire().has_value());  // exhausted

    pool.release(live[1]);
    auto h = pool.acquire();
    REQUIRE(h.has_value());              // freed slot became available again
    REQUIRE(pool.capacity() == 3);       // never grew
}
