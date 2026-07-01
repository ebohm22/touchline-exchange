// LastTradeCache specification: seeded with opening prices, updated
// from the public trade feed, and used to value net worth.

#include <catch2/catch_test_macros.hpp>

#include "exchange/app/last_trade_cache.hpp"
#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/persistent_store.hpp"
#include "exchange/custody/types.hpp"
#include "exchange/server/marketdata/market_data_publisher.hpp"
#include "exchange/server/marketdata/market_event.hpp"

using namespace exchange;
using namespace exchange::server;
using namespace exchange::server::app;

namespace {
marketdata::MarketDataEvent trade(const std::string& symbol, Price price, Qty qty) {
    return marketdata::TradeEvent{symbol, /*sequence*/ 1, price, qty};
}
}  // namespace

TEST_CASE("01 the cache reports the seeded opening price before any trade", "[last-trade-cache]") {
    marketdata::MarketDataPublisher publisher;
    LastTradeCache cache(publisher);
    cache.track("ARS", 1'340);

    REQUIRE(cache.last_price("ARS") == 1'340);
    REQUIRE(cache.last_price("UNLISTED") == 0);
}

TEST_CASE("02 a published trade updates the cached price for that symbol", "[last-trade-cache]") {
    marketdata::MarketDataPublisher publisher;
    LastTradeCache cache(publisher);
    cache.track("ARS", 1'340);

    publisher.publish("ARS", trade("ARS", 1'500, 3));

    REQUIRE(cache.last_price("ARS") == 1'500);
}

TEST_CASE("03 net_worth values holdings at the latest traded price", "[last-trade-cache]") {
    marketdata::MarketDataPublisher publisher;
    LastTradeCache cache(publisher);
    cache.track("ARS", 500);

    custody::NullStore store;
    custody::CustodyLedger ledger(store);
    ledger.open_account(2, 1'000'000);
    ledger.apply_account_fill(custody::AccountFill{2, "ARS", Side::Buy, 500, 10, 0, 1});

    // At the seeded price: cash 995,000 + 10*500 = 1,000,000.
    REQUIRE(ledger.net_worth(2, cache).total == 1'000'000);

    publisher.publish("ARS", trade("ARS", 700, 1));
    // Now valued at 700: 995,000 + 10*700 = 1,002,000.
    REQUIRE(ledger.net_worth(2, cache).total == 1'002'000);
}
