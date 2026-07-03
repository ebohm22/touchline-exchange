// LiquidationExecutor specification: the pure decision core for forced
// liquidation. Transport-agnostic -- these tests drive it directly against a
// CustodyLedger + MarginEngine + a trivial BestAskOracle double, with no
// gateway/socket involved (that wiring is a separate transport shell).

#include <catch2/catch_test_macros.hpp>

#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/liquidation_executor.hpp"
#include "exchange/custody/margin_engine.hpp"
#include "exchange/custody/persistent_store.hpp"
#include "exchange/custody/price_oracle.hpp"
#include "exchange/custody/types.hpp"

using namespace exchange;
using namespace exchange::custody;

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

class MapBestAsk : public BestAskOracle {
public:
    void set(const Symbol& s, Price p) { asks_[s] = p; }
    void clear(const Symbol& s) { asks_.erase(s); }
    std::optional<Price> best_ask(const Symbol& s) const override {
        auto it = asks_.find(s);
        if (it == asks_.end()) return std::nullopt;
        return it->second;
    }

private:
    std::unordered_map<Symbol, Price> asks_;
};

AccountFill sell(AccountId a, const Symbol& s, Price price, Qty qty, std::uint64_t seq) {
    return AccountFill{a, s, Side::Sell, price, qty, /*order_id*/ 0, seq};
}
AccountFill buy(AccountId a, const Symbol& s, Price price, Qty qty, std::uint64_t seq) {
    return AccountFill{a, s, Side::Buy, price, qty, /*order_id*/ 0, seq};
}

}  // namespace

TEST_CASE("01 the largest short liability is closed first, bounded and incremental",
          "[liquidation-executor]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 100);
    ledger.apply_account_fill(sell(2, "ARS", 100, 10, 1));  // liability 1'000, cash 1'100
    ledger.apply_account_fill(sell(2, "CHE", 100, 4, 2));   // liability 400, cash 1'500

    MapOracle prices;
    prices.set("ARS", 100);
    prices.set("CHE", 100);
    MarginEngine engine(ledger, prices, MarginConfig{});
    engine.on_position_changed(2, "ARS");
    engine.on_position_changed(2, "CHE");
    REQUIRE(engine.state(2).breached);  // equity 100 < 0.3 * 1'400 = 420

    MapBestAsk asks;
    asks.set("ARS", 100);
    asks.set("CHE", 100);
    MarginConfig cfg;
    cfg.liquidation_bound_ticks = 1;
    cfg.liquidation_chunk_fraction = 0.5;
    LiquidationExecutor executor(ledger, engine, asks, cfg);

    auto order = executor.next_order(2);
    REQUIRE(order.has_value());
    REQUIRE(order->symbol == "ARS");           // larger liability (1'000 > 400)
    REQUIRE(order->qty == 5);                  // ceil(10 * 0.5), incremental -- not the whole 10
    REQUIRE(order->limit_price == 101);        // best_ask(100) + bound_ticks(1)
}

TEST_CASE("02 an account that is not breached gets no liquidation order", "[liquidation-executor]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 1'000'000);  // ample cash
    ledger.apply_account_fill(sell(2, "ARS", 100, 10, 1));

    MapOracle prices;
    prices.set("ARS", 100);
    MarginEngine engine(ledger, prices, MarginConfig{});
    engine.on_position_changed(2, "ARS");
    REQUIRE_FALSE(engine.state(2).breached);

    MapBestAsk asks;
    asks.set("ARS", 100);
    LiquidationExecutor executor(ledger, engine, asks, MarginConfig{});

    REQUIRE_FALSE(executor.next_order(2).has_value());
}

TEST_CASE("03 a thin book with no resting ask declines to act rather than risk an absurd fill",
          "[liquidation-executor]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 100);
    ledger.apply_account_fill(sell(2, "ARS", 100, 10, 1));

    MapOracle prices;
    prices.set("ARS", 100);
    MarginEngine engine(ledger, prices, MarginConfig{});
    engine.on_position_changed(2, "ARS");
    REQUIRE(engine.state(2).breached);

    MapBestAsk asks;  // no ask set for ARS at all -- thin/empty book
    LiquidationExecutor executor(ledger, engine, asks, MarginConfig{});

    REQUIRE_FALSE(executor.next_order(2).has_value());
}

TEST_CASE("04 on_fill_settled marks the account insolvent when its last short closes at a loss "
          "that exceeds equity",
          "[liquidation-executor]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 50);
    ledger.apply_account_fill(sell(2, "ARS", 100, 10, 1));  // cash 1'050, short 10 @ 100

    MapOracle prices;
    prices.set("ARS", 100);
    MarginEngine engine(ledger, prices, MarginConfig{});
    engine.on_position_changed(2, "ARS");

    // Price spikes before the cover -- a real squeeze scenario.
    prices.set("ARS", 1'000);
    engine.on_price_update("ARS", 1'000);
    REQUIRE(engine.state(2).breached);

    MapBestAsk asks;
    LiquidationExecutor executor(ledger, engine, asks, MarginConfig{});

    // The (simulated) liquidation buy covers the whole short at the bad price.
    ledger.apply_account_fill(buy(2, "ARS", 1'000, 10, 2));  // cash 1'050 - 10'000 = -8'950
    engine.on_position_changed(2, "ARS");
    REQUIRE(engine.state(2).short_liability == 0);
    REQUIRE(engine.state(2).equity < 0);

    executor.on_fill_settled(2);

    REQUIRE(engine.is_insolvent(2));
}

TEST_CASE("05 on_fill_settled does not mark insolvent mid-liquidation while still breached",
          "[liquidation-executor]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 50);
    ledger.apply_account_fill(sell(2, "ARS", 100, 10, 1));

    MapOracle prices;
    prices.set("ARS", 1'000);
    MarginEngine engine(ledger, prices, MarginConfig{});
    engine.on_position_changed(2, "ARS");
    REQUIRE(engine.state(2).breached);

    MapBestAsk asks;
    LiquidationExecutor executor(ledger, engine, asks, MarginConfig{});

    // Only a partial cover -- still short, still breached.
    ledger.apply_account_fill(buy(2, "ARS", 1'000, 5, 2));
    engine.on_position_changed(2, "ARS");
    REQUIRE(engine.state(2).short_liability > 0);

    executor.on_fill_settled(2);

    REQUIRE_FALSE(engine.is_insolvent(2));
}
