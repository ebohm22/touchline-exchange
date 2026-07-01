// Phase 1 matching-engine specification, as executable tests.
//
// Written BEFORE the implementation (TDD). Each case pins one behavior in plain
// language. Everything goes through the public interface only (submit_order /
// cancel_order / get_book_snapshot + the construction-time fill sink) — never
// engine internals.

#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/matching_engine.hpp"

using namespace exchange;

namespace {

OrderRequest lim(Side s, Price p, Qty q) {
    return OrderRequest{s, OrderType::Limit, p, q};
}
OrderRequest mkt(Side s, Qty q) {
    return OrderRequest{s, OrderType::Market, 0, q};
}

}  // namespace

// ---------------------------------------------------------------------------
// Resting & basic matching
// ---------------------------------------------------------------------------

TEST_CASE("01 lone limit rests with no match", "[rest]") {
    MatchingEngine eng;
    SubmitResult r = eng.submit_order(lim(Side::Buy, 100, 5));

    REQUIRE(r.status == OrderStatus::Accepted);
    REQUIRE(r.fills.empty());
    REQUIRE(r.resting_qty == 5);

    BookSnapshot s = eng.get_book_snapshot();
    REQUIRE(s.bids == std::vector<PriceLevel>{{100, 5, 1}});
    REQUIRE(s.asks.empty());
}

TEST_CASE("02 exact price/qty match is a full fill, both removed", "[match]") {
    MatchingEngine eng;
    OrderId sell_id = eng.submit_order(lim(Side::Sell, 100, 10)).id;
    SubmitResult r  = eng.submit_order(lim(Side::Buy, 100, 10));

    REQUIRE(r.status == OrderStatus::Filled);
    REQUIRE(r.fills.size() == 1);
    REQUIRE(r.fills[0].resting_order_id == sell_id);
    REQUIRE(r.fills[0].incoming_order_id == r.id);
    REQUIRE(r.fills[0].trade_price == 100);
    REQUIRE(r.fills[0].trade_qty == 10);

    BookSnapshot s = eng.get_book_snapshot();
    REQUIRE(s.bids.empty());
    REQUIRE(s.asks.empty());
}

TEST_CASE("03 partial fill: incoming smaller than resting", "[partial]") {
    MatchingEngine eng;
    eng.submit_order(lim(Side::Sell, 100, 10));
    SubmitResult r = eng.submit_order(lim(Side::Buy, 100, 4));

    REQUIRE(r.status == OrderStatus::Filled);  // incoming fully filled
    REQUIRE(r.fills.size() == 1);
    REQUIRE(r.fills[0].trade_qty == 4);
    REQUIRE(r.resting_qty == 0);

    BookSnapshot s = eng.get_book_snapshot();
    REQUIRE(s.asks == std::vector<PriceLevel>{{100, 6, 1}});  // resting sell reduced
}

TEST_CASE("04 partial fill: incoming larger, residual rests", "[partial]") {
    MatchingEngine eng;
    eng.submit_order(lim(Side::Sell, 100, 4));
    SubmitResult r = eng.submit_order(lim(Side::Buy, 100, 10));

    REQUIRE(r.status == OrderStatus::PartiallyFilled);
    REQUIRE(r.fills.size() == 1);
    REQUIRE(r.fills[0].trade_qty == 4);
    REQUIRE(r.resting_qty == 6);

    BookSnapshot s = eng.get_book_snapshot();
    REQUIRE(s.bids == std::vector<PriceLevel>{{100, 6, 1}});
    REQUIRE(s.asks.empty());
}

TEST_CASE("05 incoming sweeps multiple price levels", "[partial][priority]") {
    MatchingEngine eng;
    eng.submit_order(lim(Side::Sell, 100, 5));
    eng.submit_order(lim(Side::Sell, 101, 5));
    eng.submit_order(lim(Side::Sell, 102, 5));
    SubmitResult r = eng.submit_order(lim(Side::Buy, 102, 12));

    REQUIRE(r.status == OrderStatus::Filled);
    REQUIRE(r.fills.size() == 3);
    REQUIRE(r.fills[0].trade_price == 100);
    REQUIRE(r.fills[0].trade_qty == 5);
    REQUIRE(r.fills[1].trade_price == 101);
    REQUIRE(r.fills[1].trade_qty == 5);
    REQUIRE(r.fills[2].trade_price == 102);
    REQUIRE(r.fills[2].trade_qty == 2);

    BookSnapshot s = eng.get_book_snapshot();
    REQUIRE(s.asks == std::vector<PriceLevel>{{102, 3, 1}});  // maker remainder rests
    REQUIRE(s.bids.empty());
}

// ---------------------------------------------------------------------------
// Price-time priority
// ---------------------------------------------------------------------------

TEST_CASE("06 FIFO time priority within one price level", "[priority]") {
    MatchingEngine eng;
    OrderId a = eng.submit_order(lim(Side::Sell, 100, 5)).id;
    OrderId b = eng.submit_order(lim(Side::Sell, 100, 5)).id;
    OrderId c = eng.submit_order(lim(Side::Sell, 100, 5)).id;
    SubmitResult r = eng.submit_order(lim(Side::Buy, 100, 12));

    REQUIRE(r.fills.size() == 3);
    REQUIRE(r.fills[0].resting_order_id == a);
    REQUIRE(r.fills[0].trade_qty == 5);
    REQUIRE(r.fills[1].resting_order_id == b);
    REQUIRE(r.fills[1].trade_qty == 5);
    REQUIRE(r.fills[2].resting_order_id == c);
    REQUIRE(r.fills[2].trade_qty == 2);

    BookSnapshot s = eng.get_book_snapshot();
    REQUIRE(s.asks == std::vector<PriceLevel>{{100, 3, 1}});  // C's remainder
}

TEST_CASE("07 price priority: best price fills first, regardless of arrival", "[priority]") {
    MatchingEngine eng;
    eng.submit_order(lim(Side::Sell, 102, 5));          // worse price, arrived first
    OrderId better = eng.submit_order(lim(Side::Sell, 100, 5)).id;
    SubmitResult r = eng.submit_order(lim(Side::Buy, 102, 5));

    REQUIRE(r.fills.size() == 1);
    REQUIRE(r.fills[0].resting_order_id == better);
    REQUIRE(r.fills[0].trade_price == 100);

    BookSnapshot s = eng.get_book_snapshot();
    REQUIRE(s.asks == std::vector<PriceLevel>{{102, 5, 1}});  // untouched
}

TEST_CASE("08 no cross: limit doesn't reach best opposite, rests", "[match]") {
    MatchingEngine eng;
    eng.submit_order(lim(Side::Sell, 100, 5));
    SubmitResult r = eng.submit_order(lim(Side::Buy, 99, 5));

    REQUIRE(r.status == OrderStatus::Accepted);
    REQUIRE(r.fills.empty());

    BookSnapshot s = eng.get_book_snapshot();
    REQUIRE(s.bids == std::vector<PriceLevel>{{99, 5, 1}});
    REQUIRE(s.asks == std::vector<PriceLevel>{{100, 5, 1}});
}

TEST_CASE("09 crossing is inclusive at the touch", "[match]") {
    SECTION("equal price is marketable and trades, does not rest") {
        MatchingEngine eng;
        eng.submit_order(lim(Side::Sell, 100, 5));
        SubmitResult r = eng.submit_order(lim(Side::Buy, 100, 5));
        REQUIRE(r.status == OrderStatus::Filled);
        REQUIRE(r.fills.size() == 1);
        REQUIRE(eng.get_book_snapshot().bids.empty());
        REQUIRE(eng.get_book_snapshot().asks.empty());
    }
    SECTION("one tick short does not trade and rests") {
        MatchingEngine eng;
        eng.submit_order(lim(Side::Sell, 100, 5));
        SubmitResult r = eng.submit_order(lim(Side::Buy, 99, 5));
        REQUIRE(r.fills.empty());
        REQUIRE(eng.get_book_snapshot().bids == std::vector<PriceLevel>{{99, 5, 1}});
    }
}

TEST_CASE("10 trade executes at resting price (buy aggressor)", "[match][price]") {
    MatchingEngine eng;
    OrderId sell_id = eng.submit_order(lim(Side::Sell, 100, 10)).id;
    SubmitResult r  = eng.submit_order(lim(Side::Buy, 105, 10));  // strictly better

    REQUIRE(r.fills.size() == 1);
    REQUIRE(r.fills[0].trade_price == 100);  // NOT 105, NOT a midpoint
    REQUIRE(r.fills[0].trade_qty == 10);
    REQUIRE(r.fills[0].resting_order_id == sell_id);
    REQUIRE(r.fills[0].incoming_order_id == r.id);
    REQUIRE(r.fills[0].aggressor_side == Side::Buy);
}

TEST_CASE("11 trade executes at resting price (sell aggressor)", "[match][price]") {
    MatchingEngine eng;
    OrderId buy_id = eng.submit_order(lim(Side::Buy, 100, 10)).id;
    SubmitResult r = eng.submit_order(lim(Side::Sell, 95, 10));  // strictly better

    REQUIRE(r.fills.size() == 1);
    REQUIRE(r.fills[0].trade_price == 100);
    REQUIRE(r.fills[0].resting_order_id == buy_id);
    REQUIRE(r.fills[0].aggressor_side == Side::Sell);
}

TEST_CASE("12 sweep stops at first non-crossing level", "[priority]") {
    MatchingEngine eng;
    eng.submit_order(lim(Side::Sell, 100, 5));
    eng.submit_order(lim(Side::Sell, 103, 5));
    SubmitResult r = eng.submit_order(lim(Side::Buy, 102, 20));

    REQUIRE(r.status == OrderStatus::PartiallyFilled);
    REQUIRE(r.fills.size() == 1);
    REQUIRE(r.fills[0].trade_price == 100);
    REQUIRE(r.resting_qty == 15);

    BookSnapshot s = eng.get_book_snapshot();
    REQUIRE(s.bids == std::vector<PriceLevel>{{102, 15, 1}});  // remainder rests
    REQUIRE(s.asks == std::vector<PriceLevel>{{103, 5, 1}});   // 103 untouched
}

// ---------------------------------------------------------------------------
// Cancellation
// ---------------------------------------------------------------------------

TEST_CASE("13 cancel a resting order returns true and removes it", "[cancel]") {
    MatchingEngine eng;
    OrderId id = eng.submit_order(lim(Side::Sell, 100, 5)).id;

    REQUIRE(eng.cancel_order(id) == true);
    REQUIRE(eng.get_book_snapshot().asks.empty());
}

TEST_CASE("14 cancel a non-existent id returns false, no crash", "[cancel]") {
    MatchingEngine eng;
    REQUIRE(eng.cancel_order(999) == false);
    REQUIRE(eng.get_book_snapshot().asks.empty());
    REQUIRE(eng.get_book_snapshot().bids.empty());
}

TEST_CASE("15 a cancelled order never matches", "[cancel]") {
    MatchingEngine eng;
    OrderId sell_id = eng.submit_order(lim(Side::Sell, 100, 5)).id;
    REQUIRE(eng.cancel_order(sell_id) == true);

    SubmitResult r = eng.submit_order(lim(Side::Buy, 100, 5));
    REQUIRE(r.fills.empty());  // proves true removal, not a tombstone
    REQUIRE(r.status == OrderStatus::Accepted);

    BookSnapshot s = eng.get_book_snapshot();
    REQUIRE(s.bids == std::vector<PriceLevel>{{100, 5, 1}});
    REQUIRE(s.asks.empty());
}

TEST_CASE("16 cancel a partially-filled resting order removes the residual", "[cancel][partial]") {
    MatchingEngine eng;
    OrderId sell_id = eng.submit_order(lim(Side::Sell, 100, 10)).id;
    eng.submit_order(lim(Side::Buy, 100, 4));  // sell now rests qty 6

    REQUIRE(eng.cancel_order(sell_id) == true);

    SubmitResult r = eng.submit_order(lim(Side::Buy, 100, 6));
    REQUIRE(r.fills.empty());  // the residual 6 was truly removed
    REQUIRE(eng.get_book_snapshot().bids == std::vector<PriceLevel>{{100, 6, 1}});
}

TEST_CASE("17 cancelling twice: second returns false", "[cancel]") {
    MatchingEngine eng;
    OrderId id = eng.submit_order(lim(Side::Sell, 100, 5)).id;
    REQUIRE(eng.cancel_order(id) == true);
    REQUIRE(eng.cancel_order(id) == false);  // stale index entry must not double-erase
    REQUIRE(eng.get_book_snapshot().asks.empty());
}

TEST_CASE("18 cancelling a fully-filled order returns false", "[cancel]") {
    MatchingEngine eng;
    OrderId sell_id = eng.submit_order(lim(Side::Sell, 100, 5)).id;
    SubmitResult buy = eng.submit_order(lim(Side::Buy, 100, 5));  // consumes the sell

    REQUIRE(eng.cancel_order(sell_id) == false);  // no cancel-able ghost
    REQUIRE(eng.cancel_order(buy.id) == false);   // taker never rested
}

TEST_CASE("19 cancel middle of a level, FIFO of the rest preserved", "[cancel][priority]") {
    MatchingEngine eng;
    OrderId a = eng.submit_order(lim(Side::Sell, 100, 5)).id;
    OrderId b = eng.submit_order(lim(Side::Sell, 100, 5)).id;
    OrderId c = eng.submit_order(lim(Side::Sell, 100, 5)).id;

    REQUIRE(eng.cancel_order(b) == true);  // cancel the middle

    SubmitResult r = eng.submit_order(lim(Side::Buy, 100, 10));
    REQUIRE(r.fills.size() == 2);
    REQUIRE(r.fills[0].resting_order_id == a);
    REQUIRE(r.fills[1].resting_order_id == c);  // b skipped entirely
    REQUIRE(eng.get_book_snapshot().asks.empty());
}

TEST_CASE("20 interleaved partial fills and cancels stay consistent", "[cancel][partial]") {
    MatchingEngine eng;
    OrderId s1 = eng.submit_order(lim(Side::Sell, 100, 10)).id;
    OrderId s2 = eng.submit_order(lim(Side::Sell, 100, 10)).id;
    OrderId s3 = eng.submit_order(lim(Side::Sell, 100, 10)).id;

    eng.submit_order(lim(Side::Buy, 100, 4));  // s1 -> qty 6
    REQUIRE(eng.cancel_order(s2) == true);     // cancel the middle
    eng.submit_order(lim(Side::Buy, 100, 12)); // consumes s1's 6, then 6 of s3

    // Only s3 remains, with qty 4.
    REQUIRE(eng.get_book_snapshot().asks == std::vector<PriceLevel>{{100, 4, 1}});
    REQUIRE(eng.cancel_order(s3) == true);
    REQUIRE(eng.cancel_order(s1) == false);  // fully consumed
    REQUIRE(eng.cancel_order(s2) == false);  // already cancelled
}

// ---------------------------------------------------------------------------
// Market orders (insufficient-liquidity behavior)
// ---------------------------------------------------------------------------

TEST_CASE("21 market order full fill at one level", "[market]") {
    MatchingEngine eng;
    eng.submit_order(lim(Side::Sell, 100, 5));
    SubmitResult r = eng.submit_order(mkt(Side::Buy, 5));

    REQUIRE(r.status == OrderStatus::Filled);
    REQUIRE(r.fills.size() == 1);
    REQUIRE(r.fills[0].trade_price == 100);
    REQUIRE(r.resting_qty == 0);
    REQUIRE(eng.get_book_snapshot().asks.empty());
}

TEST_CASE("22 market order into an empty book is discarded, not rejected", "[market]") {
    SECTION("buy") {
        MatchingEngine eng;
        SubmitResult r = eng.submit_order(mkt(Side::Buy, 5));
        REQUIRE(r.status == OrderStatus::Accepted);  // NOT Rejected
        REQUIRE(r.reject_reason == RejectReason::None);
        REQUIRE(r.fills.empty());
        REQUIRE(r.resting_qty == 0);
        REQUIRE(eng.get_book_snapshot().bids.empty());
    }
    SECTION("sell") {
        MatchingEngine eng;
        SubmitResult r = eng.submit_order(mkt(Side::Sell, 5));
        REQUIRE(r.status == OrderStatus::Accepted);
        REQUIRE(r.fills.empty());
        REQUIRE(eng.get_book_snapshot().asks.empty());
    }
}

TEST_CASE("23 market order sweeps available then discards remainder", "[market]") {
    MatchingEngine eng;
    eng.submit_order(lim(Side::Sell, 100, 3));
    eng.submit_order(lim(Side::Sell, 101, 3));
    SubmitResult r = eng.submit_order(mkt(Side::Buy, 10));

    REQUIRE(r.status == OrderStatus::PartiallyFilled);
    REQUIRE(r.fills.size() == 2);
    REQUIRE(r.fills[0].trade_qty == 3);
    REQUIRE(r.fills[1].trade_qty == 3);
    REQUIRE(r.resting_qty == 0);            // remainder discarded, not rested
    REQUIRE(eng.get_book_snapshot().asks.empty());
    REQUIRE(eng.get_book_snapshot().bids.empty());
}

TEST_CASE("24 market order ignores (does not validate) its price field", "[market][validate]") {
    SECTION("price zero") {
        MatchingEngine eng;
        eng.submit_order(lim(Side::Sell, 100, 5));
        SubmitResult r = eng.submit_order(OrderRequest{Side::Buy, OrderType::Market, 0, 5});
        REQUIRE(r.status == OrderStatus::Filled);
        REQUIRE(r.fills[0].trade_price == 100);
    }
    SECTION("price negative") {
        MatchingEngine eng;
        eng.submit_order(lim(Side::Sell, 100, 5));
        SubmitResult r = eng.submit_order(OrderRequest{Side::Buy, OrderType::Market, -1, 5});
        REQUIRE(r.status == OrderStatus::Filled);
        REQUIRE(r.fills[0].trade_price == 100);
    }
}

// ---------------------------------------------------------------------------
// Fill stream shape (audit/replay contract)
// ---------------------------------------------------------------------------

TEST_CASE("25 one Fill per resting order touched, no aggregation", "[fill]") {
    MatchingEngine eng;
    OrderId o1 = eng.submit_order(lim(Side::Sell, 100, 2)).id;
    OrderId o2 = eng.submit_order(lim(Side::Sell, 100, 2)).id;
    OrderId o3 = eng.submit_order(lim(Side::Sell, 101, 3)).id;
    SubmitResult r = eng.submit_order(lim(Side::Buy, 101, 6));

    REQUIRE(r.fills.size() == 3);
    REQUIRE(r.fills[0].resting_order_id == o1);
    REQUIRE(r.fills[1].resting_order_id == o2);
    REQUIRE(r.fills[2].resting_order_id == o3);
    Qty total = r.fills[0].trade_qty + r.fills[1].trade_qty + r.fills[2].trade_qty;
    REQUIRE(total == 6);
}

TEST_CASE("26 fills ordered best-price-first then FIFO", "[fill]") {
    MatchingEngine eng;
    OrderId o1 = eng.submit_order(lim(Side::Sell, 100, 2)).id;
    OrderId o2 = eng.submit_order(lim(Side::Sell, 100, 2)).id;
    OrderId o3 = eng.submit_order(lim(Side::Sell, 101, 2)).id;
    SubmitResult r = eng.submit_order(lim(Side::Buy, 101, 6));

    REQUIRE(r.fills.size() == 3);
    REQUIRE(r.fills[0].resting_order_id == o1);
    REQUIRE(r.fills[0].trade_price == 100);
    REQUIRE(r.fills[1].resting_order_id == o2);
    REQUIRE(r.fills[1].trade_price == 100);
    REQUIRE(r.fills[2].resting_order_id == o3);
    REQUIRE(r.fills[2].trade_price == 101);
}

TEST_CASE("27 an emptied price level is erased from the book", "[snapshot]") {
    MatchingEngine eng;
    eng.submit_order(lim(Side::Sell, 100, 5));
    eng.submit_order(lim(Side::Buy, 100, 5));  // full fill empties the 100 ask level

    REQUIRE(eng.get_book_snapshot().asks.empty());  // zero levels, not an empty 100

    eng.submit_order(lim(Side::Sell, 100, 3));  // fresh level at the same price
    REQUIRE(eng.get_book_snapshot().asks == std::vector<PriceLevel>{{100, 3, 1}});
}

TEST_CASE("35 the fill sink receives exactly the returned fills", "[fill][sink]") {
    std::vector<Fill> sunk;
    MatchingEngine eng([&sunk](const Fill& f) { sunk.push_back(f); });

    eng.submit_order(lim(Side::Sell, 100, 5));
    eng.submit_order(lim(Side::Sell, 101, 5));
    SubmitResult r = eng.submit_order(lim(Side::Buy, 101, 8));

    REQUIRE(sunk == r.fills);  // same count, order, and field values
}

TEST_CASE("36 fills are immutable snapshots, unaffected by later ops", "[fill]") {
    MatchingEngine eng;
    eng.submit_order(lim(Side::Sell, 100, 5));
    SubmitResult r = eng.submit_order(lim(Side::Buy, 100, 5));
    std::vector<Fill> captured = r.fills;

    // Churn the engine afterwards.
    OrderId later = eng.submit_order(lim(Side::Sell, 100, 5)).id;
    eng.cancel_order(later);

    REQUIRE(captured == r.fills);
    REQUIRE(captured[0].trade_price == 100);
    REQUIRE(captured[0].trade_qty == 5);
}

// ---------------------------------------------------------------------------
// OrderId assignment
// ---------------------------------------------------------------------------

TEST_CASE("28 order ids are engine-assigned, monotonic, and usable", "[id]") {
    MatchingEngine eng;
    OrderId i1 = eng.submit_order(lim(Side::Buy, 100, 1)).id;
    OrderId i2 = eng.submit_order(lim(Side::Buy, 99, 1)).id;
    OrderId i3 = eng.submit_order(lim(Side::Buy, 98, 1)).id;

    REQUIRE(i1 != NO_ORDER_ID);
    REQUIRE(i1 < i2);
    REQUIRE(i2 < i3);
    REQUIRE(eng.cancel_order(i3) == true);  // the returned id round-trips
}

TEST_CASE("29 a rejected order does not consume an id", "[id][validate]") {
    MatchingEngine eng;
    SubmitResult a = eng.submit_order(lim(Side::Buy, 100, 5));   // accepted -> id N
    SubmitResult bad = eng.submit_order(lim(Side::Buy, 100, 0)); // rejected
    SubmitResult b = eng.submit_order(lim(Side::Buy, 99, 5));    // accepted -> id N+1

    REQUIRE(bad.status == OrderStatus::Rejected);
    REQUIRE(bad.id == NO_ORDER_ID);
    REQUIRE(b.id == a.id + 1);  // contiguous: the reject burned no id
}

// ---------------------------------------------------------------------------
// Boundary validation
// ---------------------------------------------------------------------------

TEST_CASE("30 zero quantity is rejected", "[validate]") {
    MatchingEngine eng;
    SubmitResult r = eng.submit_order(lim(Side::Buy, 100, 0));
    REQUIRE(r.status == OrderStatus::Rejected);
    REQUIRE(r.reject_reason == RejectReason::BadQty);
    REQUIRE(r.fills.empty());
    REQUIRE(r.id == NO_ORDER_ID);
    REQUIRE(eng.get_book_snapshot().bids.empty());
}

TEST_CASE("31 negative quantity is rejected", "[validate]") {
    MatchingEngine eng;
    SubmitResult r = eng.submit_order(lim(Side::Buy, 100, -1));
    REQUIRE(r.status == OrderStatus::Rejected);
    REQUIRE(r.reject_reason == RejectReason::BadQty);
    REQUIRE(eng.get_book_snapshot().bids.empty());
}

TEST_CASE("32 quantity above MAX_QTY is rejected; the boundary is inclusive", "[validate]") {
    MatchingEngine eng;
    SubmitResult over = eng.submit_order(lim(Side::Buy, 100, MAX_QTY + 1));
    REQUIRE(over.status == OrderStatus::Rejected);
    REQUIRE(over.reject_reason == RejectReason::BadQty);

    SubmitResult at = eng.submit_order(lim(Side::Buy, 100, MAX_QTY));
    REQUIRE(at.status == OrderStatus::Accepted);  // exactly MAX_QTY is allowed
}

TEST_CASE("33 non-positive price on a LIMIT is rejected", "[validate]") {
    MatchingEngine eng;
    SubmitResult zero = eng.submit_order(lim(Side::Buy, 0, 5));
    REQUIRE(zero.status == OrderStatus::Rejected);
    REQUIRE(zero.reject_reason == RejectReason::BadPrice);

    SubmitResult neg = eng.submit_order(lim(Side::Buy, -1, 5));
    REQUIRE(neg.status == OrderStatus::Rejected);
    REQUIRE(neg.reject_reason == RejectReason::BadPrice);

    REQUIRE(eng.get_book_snapshot().bids.empty());
}

TEST_CASE("34 invalid side or unknown type is rejected", "[validate]") {
    MatchingEngine eng;
    SubmitResult bad_side =
        eng.submit_order(OrderRequest{static_cast<Side>(7), OrderType::Limit, 100, 5});
    REQUIRE(bad_side.status == OrderStatus::Rejected);
    REQUIRE(bad_side.reject_reason == RejectReason::BadSide);

    SubmitResult bad_type =
        eng.submit_order(OrderRequest{Side::Buy, static_cast<OrderType>(9), 100, 5});
    REQUIRE(bad_type.status == OrderStatus::Rejected);
    REQUIRE(bad_type.reject_reason == RejectReason::UnknownType);
}

// ---------------------------------------------------------------------------
// Snapshot shape
// ---------------------------------------------------------------------------

TEST_CASE("37 snapshot: best-first ordering and per-level aggregation", "[snapshot]") {
    MatchingEngine eng;
    eng.submit_order(lim(Side::Buy, 100, 5));
    eng.submit_order(lim(Side::Buy, 100, 3));
    eng.submit_order(lim(Side::Buy, 99, 2));
    eng.submit_order(lim(Side::Sell, 101, 4));
    eng.submit_order(lim(Side::Sell, 102, 1));

    BookSnapshot s = eng.get_book_snapshot();
    REQUIRE(s.bids == std::vector<PriceLevel>{{100, 8, 2}, {99, 2, 1}});
    REQUIRE(s.asks == std::vector<PriceLevel>{{101, 4, 1}, {102, 1, 1}});
}

TEST_CASE("38 snapshot: depth limits levels per side", "[snapshot]") {
    MatchingEngine eng;
    for (Price p : {100, 99, 98, 97, 96}) eng.submit_order(lim(Side::Buy, p, 1));
    for (Price p : {101, 102, 103, 104, 105}) eng.submit_order(lim(Side::Sell, p, 1));

    BookSnapshot top2 = eng.get_book_snapshot(2);
    REQUIRE(top2.bids.size() == 2);
    REQUIRE(top2.asks.size() == 2);
    REQUIRE(top2.bids[0].price == 100);  // highest first
    REQUIRE(top2.bids[1].price == 99);
    REQUIRE(top2.asks[0].price == 101);  // lowest first
    REQUIRE(top2.asks[1].price == 102);

    BookSnapshot all = eng.get_book_snapshot();
    REQUIRE(all.bids.size() == 5);
    REQUIRE(all.asks.size() == 5);
}

TEST_CASE("39 same-price arrivals break ties by arrival (OrderId) order", "[priority][id]") {
    MatchingEngine eng;
    OrderId first  = eng.submit_order(lim(Side::Sell, 100, 5)).id;
    OrderId second = eng.submit_order(lim(Side::Sell, 100, 5)).id;
    SubmitResult r = eng.submit_order(lim(Side::Buy, 100, 7));

    REQUIRE(r.fills.size() == 2);
    REQUIRE(r.fills[0].resting_order_id == first);   // earlier id first
    REQUIRE(r.fills[1].resting_order_id == second);
    REQUIRE(eng.get_book_snapshot().asks == std::vector<PriceLevel>{{100, 3, 1}});
}
