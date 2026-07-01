// attribute_fill specification: the bridge that turns a transport-neutral
// OutboundFill (what the sink delivers) into an account-attributed AccountFill
// (what the ledger consumes). The critical property is that it keys on
// (fill_seq, side), NOT order_id -- so every partial fill of one order reaches
// the ledger, and a replay is a no-op.

#include <catch2/catch_test_macros.hpp>

#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/persistent_store.hpp"
#include "exchange/custody/types.hpp"
#include "exchange/server/orderentry/account_attribution.hpp"
#include "exchange/server/outbound_sink.hpp"
#include "exchange/types.hpp"

using namespace exchange;
using namespace exchange::server;
using namespace exchange::server::orderentry;

TEST_CASE("01 attribute_fill maps a delivered fill to the correct signed movement", "[attribution]") {
    custody::NullStore store;
    custody::CustodyLedger ledger(store);
    ledger.open_account(2, 1'000'000);

    // OutboundFill{order_id, counterparty_id, price, qty, fill_seq}
    attribute_fill(ledger, 2, "ARS", Side::Buy, OutboundFill{10, 99, 500, 8, 1});
    REQUIRE(ledger.cash(2) == 1'000'000 - 4'000);
    REQUIRE(ledger.position(2, "ARS") == 8);

    attribute_fill(ledger, 2, "ARS", Side::Sell, OutboundFill{11, 98, 600, 3, 2});
    REQUIRE(ledger.cash(2) == 1'000'000 - 4'000 + 1'800);
    REQUIRE(ledger.position(2, "ARS") == 5);
}

TEST_CASE("02 every partial fill of one order reaches the ledger (keyed on fill_seq, not order_id)",
          "[attribution]") {
    custody::NullStore store;
    custody::CustodyLedger ledger(store);
    ledger.open_account(2, 1'000'000);

    // One aggressor buy order (order_id 201) sweeps two makers -> two OutboundFills
    // with the SAME order_id but distinct fill_seq. Keying on order_id would drop
    // the second; keying on (fill_seq, side) applies both.
    attribute_fill(ledger, 2, "ARS", Side::Buy, OutboundFill{201, 300, 500, 4, 1});
    attribute_fill(ledger, 2, "ARS", Side::Buy, OutboundFill{201, 400, 501, 6, 2});

    REQUIRE(ledger.position(2, "ARS") == 10);
    REQUIRE(ledger.cash(2) == 1'000'000 - (500 * 4) - (501 * 6));
}

TEST_CASE("03 re-attributing the same delivered fill is a no-op", "[attribution]") {
    custody::NullStore store;
    custody::CustodyLedger ledger(store);
    ledger.open_account(2, 1'000'000);

    OutboundFill fill{201, 300, 500, 4, 7};
    attribute_fill(ledger, 2, "ARS", Side::Buy, fill);
    attribute_fill(ledger, 2, "ARS", Side::Buy, fill);  // redelivery / replay

    REQUIRE(ledger.position(2, "ARS") == 4);
    REQUIRE(ledger.cash(2) == 1'000'000 - 2'000);
}
