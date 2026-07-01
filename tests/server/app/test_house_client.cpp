// HouseClient specification: the underwriter issues a club's whole
// inventory to the house and rests it as a sell, and attributes the house side
// of every fill -- so the integrity invariant (issued == house remaining + Σ
// broker holdings) genuinely cross-checks two independently-maintained totals.

#include <chrono>
#include <thread>
#include <variant>

#include <catch2/catch_test_macros.hpp>

#include "exchange/app/house_client.hpp"
#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/persistent_store.hpp"
#include "exchange/order_request.hpp"
#include "exchange/server/marketdata/market_data_publisher.hpp"
#include "exchange/server/order_router.hpp"
#include "exchange/server/orderentry/account_attribution.hpp"
#include "exchange/server/outbound_sink.hpp"

using namespace exchange;
using namespace exchange::server;
using namespace exchange::server::app;

namespace {

template <typename Pred>
bool wait_until(Pred pred) {
    for (int i = 0; i < 200; ++i) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

}  // namespace

TEST_CASE("01 listing issues the inventory to the house and integrity holds", "[house-client]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    custody::NullStore store;
    custody::CustodyLedger ledger(store);
    OrderRouter router(SymbolRegistry{{"ARS"}}, sink, market_data);
    HouseClient house(router, sink, ledger, /*house_session*/ 1000);

    house.list("ARS", 100, 10'000);

    REQUIRE(ledger.position(custody::HOUSE_ACCOUNT, "ARS") == 100);
    REQUIRE(ledger.integrity_check("ARS").issued == 100);
    REQUIRE(ledger.integrity_ok());

    router.shutdown_all();
}

TEST_CASE("02 a broker buying from the house keeps the integrity invariant", "[house-client]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    custody::NullStore store;
    custody::CustodyLedger ledger(store);
    OrderRouter router(SymbolRegistry{{"ARS"}}, sink, market_data);
    HouseClient house(router, sink, ledger, /*house_session*/ 1000);
    house.list("ARS", 100, 10'000);

    // A broker session that attributes its own (buy) side of any fill.
    constexpr custody::AccountId kBroker = 2;
    constexpr SessionId kBrokerSession = 2000;
    ledger.open_account(kBroker, 1'000'000);
    sink.connect_session(kBrokerSession, [&](OutboundEvent event) {
        if (auto* fill = std::get_if<OutboundFill>(&event)) {
            orderentry::attribute_fill(ledger, kBroker, "ARS", Side::Buy, *fill);
        }
    });

    router.route_new_order("ARS", OrderRequest{Side::Buy, OrderType::Limit, 10'000, 30}, kBrokerSession);

    REQUIRE(wait_until([&] {
        return ledger.position(kBroker, "ARS") == 30 && ledger.position(custody::HOUSE_ACCOUNT, "ARS") == 70;
    }));
    REQUIRE(ledger.cash(kBroker) == 1'000'000 - 300'000);
    REQUIRE(ledger.cash(custody::HOUSE_ACCOUNT) == 300'000);

    auto report = ledger.integrity_check("ARS");
    REQUIRE(report.balanced);
    REQUIRE(report.issued == 100);
    REQUIRE(report.house_remaining == 70);
    REQUIRE(report.sum_broker == 30);

    router.shutdown_all();
}
