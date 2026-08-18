#include <catch2/catch_amalgamated.hpp>
#include "lob/hashmap.hpp"
#include <unordered_set>
#include <random>

using lob::OrderIdMap;
using lob::Handle;

TEST_CASE("OrderIdMap insert/find/erase basic", "[hashmap]") {
    OrderIdMap map(16);
    REQUIRE(map.insert(1, Handle{0, 0}));
    REQUIRE(map.insert(2, Handle{1, 0}));
    REQUIRE_FALSE(map.insert(1, Handle{2, 0}));  // duplicate rejected

    auto h1 = map.find(1);
    REQUIRE(h1.has_value());
    REQUIRE(h1->index == 0);

    REQUIRE(map.erase(1));
    REQUIRE_FALSE(map.find(1).has_value());
    REQUIRE(map.find(2).has_value());  // unaffected by neighbour's erase
    REQUIRE_FALSE(map.erase(999));      // erasing unknown id is a no-op, returns false
}

TEST_CASE("OrderIdMap survives many interleaved insert/erase without losing entries", "[hashmap]") {
    // This is the scenario that specifically exercises probe-chain
    // correctness after tombstone-triggered rehashes (see hashmap.hpp's
    // file header on why deletions need this). A naive implementation
    // that forgets a tombstone rehash, or rehashes incorrectly, loses
    // entries silently — this test would catch that as a missing find().
    OrderIdMap map(64);
    std::unordered_set<uint64_t> reference;
    std::mt19937_64 rng(42);
    uint64_t next_id = 1;

    for (int round = 0; round < 20000; ++round) {
        int op = static_cast<int>(rng() % 3);
        if (op == 0 || reference.empty()) {
            uint64_t id = next_id++;
            map.insert(id, Handle{static_cast<uint32_t>(id), 0});
            reference.insert(id);
        } else if (op == 1 && !reference.empty()) {
            auto it = reference.begin();
            std::advance(it, rng() % reference.size());
            uint64_t id = *it;
            REQUIRE(map.erase(id));
            reference.erase(id);
        } else if (!reference.empty()) {
            auto it = reference.begin();
            std::advance(it, rng() % reference.size());
            uint64_t id = *it;
            auto h = map.find(id);
            REQUIRE(h.has_value());
            REQUIRE(h->index == static_cast<uint32_t>(id));
        }
    }

    REQUIRE(map.size() == reference.size());
    for (uint64_t id : reference) {
        REQUIRE(map.find(id).has_value());
    }
}

TEST_CASE("OrderIdMap grows correctly under sustained inserts", "[hashmap]") {
    OrderIdMap map(4);  // deliberately tiny, forces multiple rehashes
    for (uint64_t id = 1; id <= 1000; ++id) {
        REQUIRE(map.insert(id, Handle{static_cast<uint32_t>(id), 0}));
    }
    REQUIRE(map.size() == 1000);
    for (uint64_t id = 1; id <= 1000; ++id) {
        auto h = map.find(id);
        REQUIRE(h.has_value());
        REQUIRE(h->index == static_cast<uint32_t>(id));
    }
}
