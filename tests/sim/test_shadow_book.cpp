// ShadowBook: the harness's pure mirror of the engine's matching semantics
// (D2-D8). These tests pin it to the same rules the real book obeys --
// price-time priority, inclusive crossing, maker-price trades, market
// remainders discarded -- because the season harness trusts preview() to
// predict the real engine's fills exactly.

#include <catch2/catch_test_macros.hpp>

#include "exchange/sim/shadow_book.hpp"

using namespace exchange::sim;
using exchange::OrderType;
using exchange::Price;
using exchange::Qty;
using exchange::Side;

TEST_CASE("a crossing buy fills at the maker's price, price improvement to the taker",
          "[sim][shadow]") {
    ShadowBook book;
    book.rest(/*id=*/1, /*owner=*/0, Side::Sell, 1'000, 10);

    // Willing to pay 1'050; the maker asked 1'000 -> trades at 1'000 (D6).
    auto fills = book.preview(Side::Buy, OrderType::Limit, 1'050, 4);
    REQUIRE(fills.size() == 1);
    CHECK(fills[0].maker_id == 1);
    CHECK(fills[0].maker_owner == 0);
    CHECK(fills[0].price == 1'000);
    CHECK(fills[0].qty == 4);
    CHECK_FALSE(fills[0].maker_exhausted);

    CHECK(book.apply(/*id=*/2, /*owner=*/1, Side::Buy, OrderType::Limit, 1'050, 4) == 0);
    CHECK(book.resting_qty(1) == 6);  // maker reduced in place, keeps priority
}

TEST_CASE("crossing is inclusive at the touch; a non-crossing limit rests", "[sim][shadow]") {
    ShadowBook book;
    book.rest(1, 0, Side::Sell, 1'000, 5);

    // Exactly at the ask: trades (D7).
    CHECK(book.preview(Side::Buy, OrderType::Limit, 1'000, 5).size() == 1);

    // One tick below: no cross; the order rests as the new best bid.
    CHECK(book.preview(Side::Buy, OrderType::Limit, 999, 5).empty());
    CHECK(book.apply(2, 1, Side::Buy, OrderType::Limit, 999, 5) == 5);
    CHECK(book.best_bid() == 999);
    CHECK(book.is_resting(2));

    // Sell exactly at the bid: trades.
    auto fills = book.preview(Side::Sell, OrderType::Limit, 999, 2);
    REQUIRE(fills.size() == 1);
    CHECK(fills[0].price == 999);
    CHECK(fills[0].maker_id == 2);
}

TEST_CASE("the walk is best-price-first then FIFO within a level", "[sim][shadow]") {
    ShadowBook book;
    book.rest(1, 0, Side::Sell, 1'010, 3);  // worse price
    book.rest(2, 1, Side::Sell, 1'000, 2);  // best price, first in
    book.rest(3, 2, Side::Sell, 1'000, 2);  // best price, second in

    auto fills = book.preview(Side::Buy, OrderType::Limit, 1'010, 6);
    REQUIRE(fills.size() == 3);
    CHECK(fills[0].maker_id == 2);  // best level, FIFO front
    CHECK(fills[0].maker_exhausted);
    CHECK(fills[1].maker_id == 3);
    CHECK(fills[2].maker_id == 1);  // then the worse level
    CHECK(fills[2].price == 1'010);
    CHECK(fills[2].qty == 2);

    CHECK(book.apply(9, 3, Side::Buy, OrderType::Limit, 1'010, 6) == 0);
    CHECK(book.resting_qty(1) == 1);
    CHECK_FALSE(book.is_resting(2));
    CHECK_FALSE(book.is_resting(3));
}

TEST_CASE("a partially-filled limit rests its remainder at its own price", "[sim][shadow]") {
    ShadowBook book;
    book.rest(1, 0, Side::Sell, 1'000, 4);

    CHECK(book.apply(2, 1, Side::Buy, OrderType::Limit, 1'000, 10) == 6);
    CHECK_FALSE(book.is_resting(1));
    CHECK(book.is_resting(2));
    CHECK(book.resting_qty(2) == 6);
    CHECK(book.best_bid() == 1'000);
    CHECK(book.best_ask() == 0);  // ask side empty now
}

TEST_CASE("a market order sweeps what exists and discards the remainder", "[sim][shadow]") {
    ShadowBook book;
    book.rest(1, 0, Side::Sell, 1'000, 3);
    book.rest(2, 1, Side::Sell, 1'020, 3);

    // Price on a market order is ignored; it walks every level.
    auto fills = book.preview(Side::Buy, OrderType::Market, /*price=*/0, 10);
    REQUIRE(fills.size() == 2);
    CHECK(fills[1].price == 1'020);

    CHECK(book.apply(3, 2, Side::Buy, OrderType::Market, 0, 10) == 0);  // remainder discarded
    CHECK_FALSE(book.is_resting(3));
    CHECK(book.best_ask() == 0);

    // Market into an empty opposite side: no fills, nothing rests.
    CHECK(book.preview(Side::Buy, OrderType::Market, 0, 5).empty());
    CHECK(book.apply(4, 2, Side::Buy, OrderType::Market, 0, 5) == 0);
    CHECK_FALSE(book.is_resting(4));
}

TEST_CASE("cancel removes a resting order; cancelling anything else reports false", "[sim][shadow]") {
    ShadowBook book;
    book.rest(1, 0, Side::Buy, 990, 5);
    CHECK(book.resting_order_count() == 1);

    CHECK(book.cancel(1));
    CHECK_FALSE(book.is_resting(1));
    CHECK(book.resting_order_count() == 0);
    CHECK(book.best_bid() == 0);

    CHECK_FALSE(book.cancel(1));   // already gone
    CHECK_FALSE(book.cancel(42));  // never existed
}

TEST_CASE("house orders enter with an unknown id that is learned from the first fill",
          "[sim][shadow]") {
    ShadowBook book;
    book.rest(/*id=*/0, kHouseOwner, Side::Sell, 1'000, 100);  // IPO inventory, wire id unknown
    CHECK(book.resting_order_count() == 1);

    auto fills = book.preview(Side::Buy, OrderType::Limit, 1'000, 10);
    REQUIRE(fills.size() == 1);
    CHECK(fills[0].maker_id == 0);
    CHECK(fills[0].maker_owner == kHouseOwner);

    // The real fill's counterparty field said the house ask is order 17.
    CHECK(book.learn_maker_id(Side::Sell, 1'000, 17));
    CHECK(book.is_resting(17));
    CHECK(book.owner_of(17) == kHouseOwner);

    auto known = book.preview(Side::Buy, OrderType::Limit, 1'000, 10);
    REQUIRE(known.size() == 1);
    CHECK(known[0].maker_id == 17);

    // Nothing left to learn at that level.
    CHECK_FALSE(book.learn_maker_id(Side::Sell, 1'000, 18));
    CHECK(book.resting_qty(17) == 100);
}

TEST_CASE("apply consumes exactly what preview predicted", "[sim][shadow]") {
    ShadowBook book;
    book.rest(1, 0, Side::Sell, 1'000, 2);
    book.rest(2, 1, Side::Sell, 1'005, 4);
    book.rest(3, 2, Side::Sell, 1'010, 8);

    auto expected = book.preview(Side::Buy, OrderType::Limit, 1'007, 10);
    REQUIRE(expected.size() == 2);
    CHECK(expected[0].qty == 2);
    CHECK(expected[1].qty == 4);

    // 6 filled, 4 rest at 1'007 (below the untouched 1'010 ask).
    CHECK(book.apply(4, 3, Side::Buy, OrderType::Limit, 1'007, 10) == 4);
    CHECK(book.best_bid() == 1'007);
    CHECK(book.best_ask() == 1'010);
    CHECK(book.resting_qty(3) == 8);
}

TEST_CASE("best-of-book qty aggregates the touch level, like the public feed", "[sim][shadow]") {
    ShadowBook book;
    CHECK(book.best_bid_qty() == 0);  // empty sides report zero, matching best_bid()/best_ask()
    CHECK(book.best_ask_qty() == 0);

    book.rest(1, 0, Side::Buy, 990, 4);
    book.rest(2, 1, Side::Buy, 990, 6);   // same level: aggregate
    book.rest(3, 2, Side::Buy, 980, 50);  // worse level: never counted
    book.rest(4, 0, Side::Sell, 1'000, 7);
    CHECK(book.best_bid_qty() == 10);
    CHECK(book.best_ask_qty() == 7);

    // A partial fill against the touch reduces the aggregate in place.
    book.apply(5, 3, Side::Sell, OrderType::Limit, 990, 3);
    CHECK(book.best_bid_qty() == 7);

    // Consuming the whole level moves the touch (and its aggregate) down.
    book.apply(6, 3, Side::Sell, OrderType::Limit, 990, 7);
    CHECK(book.best_bid() == 980);
    CHECK(book.best_bid_qty() == 50);

    // Cancelling the lone ask empties that side.
    CHECK(book.cancel(4));
    CHECK(book.best_ask_qty() == 0);
}

TEST_CASE("withdraw_owner removes every order of one owner, learned id or not",
          "[sim][shadow]") {
    ShadowBook book;
    book.rest(/*id=*/0, kHouseOwner, Side::Sell, 1'000, 100);  // house, unknown wire id
    book.rest(/*id=*/7, /*owner=*/0, Side::Sell, 1'010, 20);   // a bot's ask, one level up
    book.rest(/*id=*/8, /*owner=*/0, Side::Buy, 980, 5);       // a bot's bid

    // The house's whole ask is withdrawn (its unknown-id order included),
    // leaving the bot orders untouched.
    CHECK(book.withdraw_owner(kHouseOwner) == 100);
    CHECK(book.best_ask() == 1'010);      // only the bot ask remains
    CHECK(book.best_ask_qty() == 20);
    CHECK(book.best_bid() == 980);

    // A second withdraw finds nothing.
    CHECK(book.withdraw_owner(kHouseOwner) == 0);

    // The same works once the wire id has been learned (moved into the index).
    book.rest(/*id=*/0, kHouseOwner, Side::Sell, 990, 40);
    CHECK(book.learn_maker_id(Side::Sell, 990, /*id=*/55));
    CHECK(book.is_resting(55));
    CHECK(book.withdraw_owner(kHouseOwner) == 40);
    CHECK_FALSE(book.is_resting(55));
    CHECK(book.best_ask() == 1'010);      // bot ask still there
}
