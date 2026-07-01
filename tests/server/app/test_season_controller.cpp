// SeasonController specification: the final net-worth leaderboard,
// relegation cash-out at the final price, and the freeze flag.

#include <unordered_map>

#include <catch2/catch_test_macros.hpp>

#include "exchange/app/season_controller.hpp"
#include "exchange/custody/account_registry.hpp"
#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/persistent_store.hpp"
#include "exchange/custody/price_oracle.hpp"

using namespace exchange;
using namespace exchange::custody;
using namespace exchange::server::app;

namespace {
class MapOracle : public PriceOracle {
public:
    void set(const Symbol& s, Price p) { prices_[s] = p; }
    Price last_price(const Symbol& s) const override {
        auto it = prices_.find(s);
        return it == prices_.end() ? 0 : it->second;
    }

private:
    std::unordered_map<Symbol, Price> prices_;
};
constexpr Cents kStart = 1'000'000;
}  // namespace

TEST_CASE("01 the leaderboard ranks brokers by net worth, highest first", "[season-controller]") {
    NullStore store;
    CustodyLedger ledger(store);
    AccountRegistry registry(store, ledger, kStart);
    auto alice = registry.signup("alice").account.id;
    auto bob = registry.signup("bob").account.id;
    ledger.issue_shares(alice, "ARS", 10);  // alice holds 10 ARS on top of her cash

    MapOracle oracle;
    oracle.set("ARS", 1'000);

    SeasonController season(ledger, registry);
    auto board = season.leaderboard(oracle);

    REQUIRE(board.size() == 2);
    REQUIRE(board[0].id == alice);  // 1,000,000 + 10*1000
    REQUIRE(board[0].net_worth == kStart + 10'000);
    REQUIRE(board[1].id == bob);
    REQUIRE(board[1].net_worth == kStart);
}

TEST_CASE("02 relegation cashes out holders at the final price and zeroes positions",
          "[season-controller]") {
    NullStore store;
    CustodyLedger ledger(store);
    AccountRegistry registry(store, ledger, kStart);
    auto alice = registry.signup("alice").account.id;
    ledger.issue_shares(alice, "BUR", 5);  // Burnley, about to be relegated

    MapOracle final_prices;
    final_prices.set("BUR", 800);

    SeasonController season(ledger, registry);
    season.settle_relegation({"BUR"}, final_prices);

    REQUIRE(ledger.cash(alice) == kStart + 5 * 800);
    REQUIRE(ledger.position(alice, "BUR") == 0);
}

TEST_CASE("03 freeze sets the flag the gateway observes", "[season-controller]") {
    NullStore store;
    CustodyLedger ledger(store);
    AccountRegistry registry(store, ledger, kStart);
    SeasonController season(ledger, registry);

    REQUIRE_FALSE(season.is_frozen());
    REQUIRE_FALSE(season.freeze_flag()->load());
    season.freeze();
    REQUIRE(season.is_frozen());
    REQUIRE(season.freeze_flag()->load());
}
