// scenarios.hpp — golden scenario tests, shared between NaiveBook and
// FastBook via template instantiation. Both implementations must produce
// byte-identical (in the sense of operator==) event streams and resulting
// book state for every scenario here. This is the human-designed
// complement to the differential fuzzer: the fuzzer finds bugs you didn't
// think of, this file proves the specific rules from SPEC.md §2 that an
// interviewer will ask about by name.
#pragma once

#include "lob/types.hpp"
#include "lob/order.hpp"
#include "lob/concepts.hpp"
#include <catch2/catch_amalgamated.hpp>

namespace lob::test {

using lob::Side;
using lob::OrderType;
using lob::NewOrder;
using lob::RecordingSink;
using lob::RejectReason;
using lob::BookUpdateKind;

template <typename Book>
void run_golden_scenarios() {

    SECTION("resting order with no cross") {
        Book book;
        RecordingSink sink;
        book.add(NewOrder{1, 100, 10, 0, Side::Buy, OrderType::Limit, 1}, sink);
        REQUIRE(sink.trades.empty());
        REQUIRE(book.best_bid() == 100);
        REQUIRE(book.best_ask() == lob::kInvalidPrice);
        REQUIRE(book.depth_at(Side::Buy, 100) == 10);
    }

    SECTION("partial fill: aggressor smaller than resting order") {
        Book book;
        RecordingSink sink;
        book.add(NewOrder{1, 100, 10, 0, Side::Sell, OrderType::Limit, 1}, sink);
        sink.clear();
        book.add(NewOrder{2, 100, 4, 0, Side::Buy, OrderType::Limit, 2}, sink);

        REQUIRE(sink.trades.size() == 1);
        REQUIRE(sink.trades[0].qty == 4);
        REQUIRE(sink.trades[0].price == 100);
        REQUIRE(book.depth_at(Side::Sell, 100) == 6);   // resting order partially filled, still there
        REQUIRE(book.best_bid() == lob::kInvalidPrice); // aggressor fully filled, nothing rests
    }

    SECTION("sweep multiple price levels") {
        Book book;
        RecordingSink sink;
        book.add(NewOrder{1, 100, 5, 0, Side::Sell, OrderType::Limit, 1}, sink);
        book.add(NewOrder{2, 101, 5, 0, Side::Sell, OrderType::Limit, 1}, sink);
        book.add(NewOrder{3, 102, 5, 0, Side::Sell, OrderType::Limit, 1}, sink);
        sink.clear();

        book.add(NewOrder{4, 102, 12, 0, Side::Buy, OrderType::Limit, 2}, sink);

        REQUIRE(sink.trades.size() == 3);
        REQUIRE(sink.trades[0].price == 100);  // best price fills first
        REQUIRE(sink.trades[1].price == 101);
        REQUIRE(sink.trades[2].price == 102);
        REQUIRE(sink.trades[2].qty == 2);      // sweeps into the third level partially
        REQUIRE(book.depth_at(Side::Sell, 102) == 3);
        REQUIRE(book.best_ask() == 102);
    }

    SECTION("price-time priority: earlier order at same price fills first") {
        Book book;
        RecordingSink sink;
        book.add(NewOrder{1, 100, 5, 0, Side::Sell, OrderType::Limit, 1}, sink);
        book.add(NewOrder{2, 100, 5, 0, Side::Sell, OrderType::Limit, 1}, sink);
        sink.clear();

        book.add(NewOrder{3, 100, 5, 0, Side::Buy, OrderType::Limit, 2}, sink);
        REQUIRE(sink.trades.size() == 1);
        REQUIRE(sink.trades[0].resting_id == 1);  // FIFO: order 1 arrived first
        REQUIRE(book.depth_at(Side::Sell, 100) == 5);  // order 2 untouched
    }

    SECTION("modify down retains queue priority") {
        Book book;
        RecordingSink sink;
        book.add(NewOrder{1, 100, 10, 0, Side::Sell, OrderType::Limit, 1}, sink);
        book.add(NewOrder{2, 100, 10, 0, Side::Sell, OrderType::Limit, 1}, sink);
        book.modify(1, 100, 4, sink);   // shrink order 1's qty; price unchanged
        sink.clear();

        book.add(NewOrder{3, 100, 4, 0, Side::Buy, OrderType::Limit, 2}, sink);
        REQUIRE(sink.trades.size() == 1);
        REQUIRE(sink.trades[0].resting_id == 1);  // still first in queue despite the modify
    }

    SECTION("modify up loses queue priority") {
        Book book;
        RecordingSink sink;
        book.add(NewOrder{1, 100, 4, 0, Side::Sell, OrderType::Limit, 1}, sink);
        book.add(NewOrder{2, 100, 10, 0, Side::Sell, OrderType::Limit, 1}, sink);
        book.modify(1, 100, 20, sink);  // increase qty -> loses priority, moves to back
        sink.clear();

        book.add(NewOrder{3, 100, 10, 0, Side::Buy, OrderType::Limit, 2}, sink);
        REQUIRE(sink.trades.size() == 1);
        REQUIRE(sink.trades[0].resting_id == 2);  // order 2 now has priority
    }

    SECTION("modify price loses queue priority") {
        Book book;
        RecordingSink sink;
        book.add(NewOrder{1, 100, 5, 0, Side::Sell, OrderType::Limit, 1}, sink);
        book.modify(1, 99, 5, sink);  // price change -> new level, loses any prior priority
        REQUIRE(book.best_ask() == 99);
        REQUIRE(book.depth_at(Side::Sell, 100) == 0);
    }

    SECTION("IOC fills what's available and cancels the remainder") {
        Book book;
        RecordingSink sink;
        book.add(NewOrder{1, 100, 5, 0, Side::Sell, OrderType::Limit, 1}, sink);
        sink.clear();

        book.add(NewOrder{2, 100, 20, 0, Side::Buy, OrderType::IOC, 2}, sink);
        REQUIRE(sink.trades.size() == 1);
        REQUIRE(sink.trades[0].qty == 5);
        REQUIRE(book.best_bid() == lob::kInvalidPrice);  // remainder (15) never rests
        REQUIRE(book.best_ask() == lob::kInvalidPrice);
    }

    SECTION("FOK rejects entirely when liquidity is insufficient") {
        Book book;
        RecordingSink sink;
        book.add(NewOrder{1, 100, 5, 0, Side::Sell, OrderType::Limit, 1}, sink);
        sink.clear();

        book.add(NewOrder{2, 100, 20, 0, Side::Buy, OrderType::FOK, 2}, sink);
        REQUIRE(sink.trades.empty());
        REQUIRE(sink.rejects.size() == 1);
        REQUIRE(sink.rejects[0].reason == RejectReason::FokUnfillable);
        REQUIRE(book.depth_at(Side::Sell, 100) == 5);  // untouched — all-or-nothing
    }

    SECTION("FOK fills completely when liquidity suffices") {
        Book book;
        RecordingSink sink;
        book.add(NewOrder{1, 100, 20, 0, Side::Sell, OrderType::Limit, 1}, sink);
        sink.clear();

        book.add(NewOrder{2, 100, 20, 0, Side::Buy, OrderType::FOK, 2}, sink);
        REQUIRE(sink.trades.size() == 1);
        REQUIRE(sink.trades[0].qty == 20);
    }

    SECTION("post-only rejects when it would cross") {
        Book book;
        RecordingSink sink;
        book.add(NewOrder{1, 100, 5, 0, Side::Sell, OrderType::Limit, 1}, sink);
        sink.clear();

        book.add(NewOrder{2, 101, 5, 0, Side::Buy, OrderType::PostOnly, 2}, sink);
        REQUIRE(sink.trades.empty());
        REQUIRE(sink.rejects.size() == 1);
        REQUIRE(sink.rejects[0].reason == RejectReason::WouldCross);
    }

    SECTION("post-only rests normally when it would not cross") {
        Book book;
        RecordingSink sink;
        book.add(NewOrder{1, 100, 5, 0, Side::Sell, OrderType::Limit, 1}, sink);
        sink.clear();

        book.add(NewOrder{2, 99, 5, 0, Side::Buy, OrderType::PostOnly, 2}, sink);
        REQUIRE(sink.rejects.empty());
        REQUIRE(book.best_bid() == 99);
    }

    SECTION("iceberg refresh exposes only the clip and goes to the back on refresh") {
        Book book;
        RecordingSink sink;
        // Iceberg: total 30, clip 10 -> initially shows 10, hides 20.
        book.add(NewOrder{1, 100, 30, 10, Side::Sell, OrderType::Limit, 1}, sink);
        book.add(NewOrder{2, 100, 10, 0, Side::Sell, OrderType::Limit, 1}, sink);  // arrives after, full 10 shown
        REQUIRE(book.depth_at(Side::Sell, 100) == 20);  // 10 visible from iceberg + 10 from order 2
        sink.clear();

        // Exactly enough to exhaust the iceberg's first displayed clip.
        book.add(NewOrder{3, 100, 10, 0, Side::Buy, OrderType::Limit, 2}, sink);
        REQUIRE(sink.trades.size() == 1);
        REQUIRE(sink.trades[0].resting_id == 1);  // iceberg had priority (arrived first)

        bool saw_refresh = false;
        for (const auto& u : sink.updates)
            if (u.kind == BookUpdateKind::IcebergRefresh) saw_refresh = true;
        REQUIRE(saw_refresh);

        sink.clear();
        // Now order 2 (plain, unchanged) should fill BEFORE the refreshed
        // iceberg slice, because the refresh sent order 1 to the back.
        book.add(NewOrder{4, 100, 10, 0, Side::Buy, OrderType::Limit, 2}, sink);
        REQUIRE(sink.trades.size() == 1);
        REQUIRE(sink.trades[0].resting_id == 2);
    }

    SECTION("self-trade prevention cancels the aggressor's remainder") {
        Book book;
        RecordingSink sink;
        book.add(NewOrder{1, 100, 10, 0, Side::Sell, OrderType::Limit, /*participant=*/7}, sink);
        sink.clear();

        book.add(NewOrder{2, 100, 5, 0, Side::Buy, OrderType::Limit, /*participant=*/7}, sink);
        REQUIRE(sink.trades.empty());
        REQUIRE(sink.rejects.size() == 1);
        REQUIRE(sink.rejects[0].reason == RejectReason::SelfTrade);
        REQUIRE(book.depth_at(Side::Sell, 100) == 10);  // resting order untouched
        REQUIRE(book.best_bid() == lob::kInvalidPrice);  // aggressor did not rest either
    }

    SECTION("cancel of a partially filled order") {
        Book book;
        RecordingSink sink;
        book.add(NewOrder{1, 100, 10, 0, Side::Sell, OrderType::Limit, 1}, sink);
        book.add(NewOrder{2, 100, 4, 0, Side::Buy, OrderType::Limit, 2}, sink);  // partial fill, 6 left
        sink.clear();

        book.cancel(1, sink);
        REQUIRE(book.depth_at(Side::Sell, 100) == 0);
        REQUIRE(book.best_ask() == lob::kInvalidPrice);
    }

    SECTION("market order sweeps regardless of price and stops when book exhausts") {
        Book book;
        RecordingSink sink;
        book.add(NewOrder{1, 100, 5, 0, Side::Sell, OrderType::Limit, 1}, sink);
        sink.clear();

        book.add(NewOrder{2, lob::kInvalidPrice, 20, 0, Side::Buy, OrderType::Market, 2}, sink);
        REQUIRE(sink.trades.size() == 1);
        REQUIRE(sink.trades[0].qty == 5);
        REQUIRE(book.best_ask() == lob::kInvalidPrice);
    }

    SECTION("cancel of unknown order id is rejected") {
        Book book;
        RecordingSink sink;
        book.cancel(999, sink);
        REQUIRE(sink.rejects.size() == 1);
        REQUIRE(sink.rejects[0].reason == RejectReason::UnknownOrderId);
    }

    SECTION("book never crosses after a sequence of resting adds") {
        Book book;
        RecordingSink sink;
        book.add(NewOrder{1, 98, 5, 0, Side::Buy, OrderType::Limit, 1}, sink);
        book.add(NewOrder{2, 99, 5, 0, Side::Buy, OrderType::Limit, 1}, sink);
        book.add(NewOrder{3, 105, 5, 0, Side::Sell, OrderType::Limit, 1}, sink);
        book.add(NewOrder{4, 104, 5, 0, Side::Sell, OrderType::Limit, 1}, sink);
        REQUIRE(book.best_bid() < book.best_ask());
    }
}

}  // namespace lob::test
